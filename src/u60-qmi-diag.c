// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-qmi-diag.c - Native Qualcomm QMI/DIAG/QSH hardware bridge for U60 Pro (SDX75 / B31)
 *
 * Runs against the device's stock ABI shared libraries via:
 *   /proc/1/root/lib/ld-musl-aarch64.so.1 --library-path /proc/1/root/usr/lib:/proc/1/root/lib
 *
 * Capabilities:
 *   1. ambr            - Live 3GPP 5GSM Session-AMBR (DL/UL Mbps) + 5QI/QCI + DNN via vendor QMI 0x100 Msg 0x000D
 *                        (plus /proc/1/root/data/logfs/key.log & AT fallback)
 *   2. lock-lte        - 4G LTE Cell Lock (PCI + EARFCN) via QMI NAS Msg 0x00D8
 *   3. unlock-lte      - Clear 4G LTE Cell Lock via QMI NAS Msg 0x00D8
 *   4. lock-nr         - 5G NR SA Cell Lock (PCI + NR-ARFCN + SCS) via QMI NAS Msg 0x010E
 *   5. unlock-nr       - Clear 5G NR SA Cell Lock via QMI NAS Msg 0x010E
 *   6. set-imei        - Modify IMEI (NV 550 in /nvefs/nvconfig.ini) via libdiag.so.1 DCI EFS client
 *      set-imei2       - Same for the second slot ([NV_EFS0] filepath=/nvm/context1/550)
 *      get-imei2       - Read IMEI2 through the stock DMS subscription-2 binding,
 *                        with NV 550 / nvconfig.ini / local cache fallbacks
 *   7. stream-neighbors- True real-time, zero-disk-IO 4G/5G neighbor cell engine via libdiag.so.1
 *                        CALLBACK_MODE (6) + 0x4B 0x44 0x9001 QSH live trace + QMI NAS 0x0043 fusion
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* -------------------- QMI CCI Dynamic Types -------------------- */
typedef void *qmi_idl_service_object_type;
typedef void *qmi_client_type;

typedef struct {
    uint64_t opaque[8];
} qmi_service_info;

typedef struct {
    uint64_t opaque[16];
} qmi_cci_os_signal_type;

typedef qmi_idl_service_object_type (*get_svc_obj_fn)(int32_t maj, int32_t min, int32_t tool);
typedef int (*qmi_client_notifier_init_fn)(qmi_idl_service_object_type svc_obj,
                                           qmi_cci_os_signal_type *os_params,
                                           qmi_client_type *user_handle);
typedef int (*qmi_client_get_service_list_fn)(qmi_idl_service_object_type svc_obj,
                                              qmi_service_info *info_array,
                                              unsigned int *num_entries,
                                              unsigned int *num_services);
typedef int (*qmi_client_init_fn)(qmi_service_info *service_info,
                                  qmi_idl_service_object_type service_obj,
                                  void *ind_cb,
                                  void *ind_cb_data,
                                  qmi_cci_os_signal_type *os_params,
                                  qmi_client_type *user_handle);
typedef int (*qmi_client_send_msg_sync_fn)(qmi_client_type user_handle,
                                           unsigned int msg_id,
                                           void *req_c_struct,
                                           unsigned int req_c_struct_len,
                                           void *resp_c_struct,
                                           unsigned int resp_c_struct_len,
                                           unsigned int timeout_msecs);
typedef int (*qmi_client_release_fn)(qmi_client_type user_handle);

/* -------------------- DIAG LSM Dynamic Types -------------------- */
#define DIAG_DCI_NO_ERROR 1001
#define DIAG_RSP_MAX      8192
#define DIAG_NO_LOGGING_MODE 3
#define DIAG_CALLBACK_MODE   6

typedef int (*Diag_LSM_Init_fn)(void *);
typedef int (*Diag_LSM_DeInit_fn)(void);
typedef int (*diag_register_dci_client_fn)(int *, void *, int, void *, void *);
typedef int (*diag_get_dci_support_list_fn)(void *);
typedef int (*diag_send_dci_async_req_fn)(int, void *, int, void *, int, void *, void *);
typedef int (*diag_release_dci_client_fn)(int *);
typedef int (*diag_register_callback_fn)(int (*cb)(unsigned char *, int, void *), void *);
typedef void (*diag_switch_logging_fn)(int mode, const char *dir_location);
typedef int (*diag_callback_send_data_fn)(int proc_id, unsigned char *buf, int len);
typedef int (*diag_callback_send_data_hdlc_fn)(int proc_id, unsigned char *buf, int len);
typedef int (*diag_register_dci_stream_fn)(void (*log_cb)(unsigned char *, int), void (*evt_cb)(unsigned char *, int));
typedef int (*diag_log_stream_config_fn)(int client_id, int set_flag, uint16_t *log_codes, int num_codes);

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *buf, int *off, uint32_t v) {
    buf[(*off)++] = (uint8_t)(v & 0xff);
    buf[(*off)++] = (uint8_t)((v >> 8) & 0xff);
    buf[(*off)++] = (uint8_t)((v >> 16) & 0xff);
    buf[(*off)++] = (uint8_t)((v >> 24) & 0xff);
}

/* -------------------- QMI Client Helper -------------------- */
typedef struct {
    void *cci, *svc;
    qmi_cci_os_signal_type os_notif, os_cli;
    qmi_client_type notifier, client;
    qmi_client_send_msg_sync_fn send;
    qmi_client_release_fn release;
} QmiContext;

static void close_qmi_service(QmiContext *ctx) {
    if (ctx->client) ctx->release(ctx->client);
    if (ctx->notifier) ctx->release(ctx->notifier);
    if (ctx->svc) dlclose(ctx->svc);
    if (ctx->cci) dlclose(ctx->cci);
    memset(ctx, 0, sizeof(*ctx));
}

static int open_qmi_service(const char *svc_lib, const char *svc_sym,
                            int32_t maj, int32_t min, int32_t tool,
                            QmiContext *ctx,
                            char *err, size_t err_sz)
{
    ctx->cci = dlopen("libqmi_cci.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!ctx->cci) ctx->cci = dlopen("/proc/1/root/usr/lib/libqmi_cci.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!ctx->cci) {
        snprintf(err, err_sz, "dlopen libqmi_cci: %s", dlerror());
        goto fail;
    }
    ctx->svc = dlopen(svc_lib, RTLD_NOW | RTLD_GLOBAL);
    if (!ctx->svc) {
        char alt[256];
        snprintf(alt, sizeof(alt), "/proc/1/root/usr/lib/%s", svc_lib);
        ctx->svc = dlopen(alt, RTLD_NOW | RTLD_GLOBAL);
    }
    if (!ctx->svc) {
        snprintf(err, err_sz, "dlopen %s: %s", svc_lib, dlerror());
        goto fail;
    }

    get_svc_obj_fn get_obj = (get_svc_obj_fn)dlsym(ctx->svc, svc_sym);
    qmi_client_notifier_init_fn fn_notif = (qmi_client_notifier_init_fn)dlsym(ctx->cci, "qmi_client_notifier_init");
    qmi_client_get_service_list_fn fn_list = (qmi_client_get_service_list_fn)dlsym(ctx->cci, "qmi_client_get_service_list");
    qmi_client_init_fn fn_init = (qmi_client_init_fn)dlsym(ctx->cci, "qmi_client_init");
    qmi_client_send_msg_sync_fn fn_send = (qmi_client_send_msg_sync_fn)dlsym(ctx->cci, "qmi_client_send_msg_sync");
    ctx->release = (qmi_client_release_fn)dlsym(ctx->cci, "qmi_client_release");

    if (!get_obj || !fn_notif || !fn_list || !fn_init || !fn_send || !ctx->release) {
        snprintf(err, err_sz, "missing QMI CCI symbol");
        goto fail;
    }

    qmi_idl_service_object_type obj = get_obj(maj, min, tool);
    if (!obj) {
        snprintf(err, err_sz, "%s(%d,%d,%d) returned NULL", svc_sym, maj, min, tool);
        goto fail;
    }

    int rc = fn_notif(obj, &ctx->os_notif, &ctx->notifier);
    if (rc != 0 || !ctx->notifier) {
        snprintf(err, err_sz, "qmi_client_notifier_init rc=%d", rc);
        goto fail;
    }

    qmi_service_info infos[8];
    unsigned int num_entries = 8, num_services = 0;
    rc = -1;
    for (int retry = 0; retry < 15; retry++) {
        num_entries = 8;
        num_services = 0;
        rc = fn_list(obj, infos, &num_entries, &num_services);
        if (rc == 0 && num_entries > 0)
            break;
        usleep(100000);
    }
    if (rc != 0 || num_entries == 0) {
        snprintf(err, err_sz, "qmi_client_get_service_list rc=%d entries=%u", rc, num_entries);
        goto fail;
    }

    rc = fn_init(&infos[0], obj, NULL, NULL, &ctx->os_cli, &ctx->client);
    if (rc != 0 || !ctx->client) {
        snprintf(err, err_sz, "qmi_client_init rc=%d", rc);
        goto fail;
    }

    ctx->send = fn_send;
    if (svc_sym && strcmp(svc_sym, "nas_get_service_object_internal_v01") == 0) {
        bool is_int = false;
        FILE *sf = fopen("/tmp/u60-state.json", "r");
        if (sf) {
            char sbuf[1024];
            size_t sn = fread(sbuf, 1, sizeof(sbuf) - 1, sf);
            fclose(sf);
            sbuf[sn] = '\0';
            if (strstr(sbuf, "\"current_sim\":\"internal\"") ||
                strstr(sbuf, "\"current_sim\": \"internal\"") ||
                strstr(sbuf, "\"sim_session\":\"internal\"") ||
                strstr(sbuf, "\"sim_session\": \"internal\"")) {
                is_int = true;
            }
        }
        if (is_int) {
            uint32_t subs_secondary = 1; /* NAS_SECONDARY_SUBSCRIPTION_V01 */
            uint8_t bresp[16] = {0};
            (void)fn_send(ctx->client, 0x0045, &subs_secondary, sizeof(subs_secondary),
                          bresp, sizeof(bresp), 1500);
        }
    }
    return 0;
fail:
    close_qmi_service(ctx);
    return -1;
}

/* -------------------- 1. Session-AMBR & 5QI / QCI -------------------- */
static double ambr_unit_to_mbps_factor(int unit) {
    /* 3GPP TS 24.501 Table 9.11.4.14.1:
     * 1=1kbps, 2=4kbps, 3=16kbps, 4=64kbps, 5=256kbps,
     * 6=1Mbps, 7=4Mbps, 8=16Mbps, 9=64Mbps, 10=256Mbps,
     * 11=1Gbps(1000Mbps), 12=4Gbps, 13=16Gbps ... */
    switch (unit) {
        case 1:  return 0.001;
        case 2:  return 0.004;
        case 3:  return 0.016;
        case 4:  return 0.064;
        case 5:  return 0.256;
        case 6:  return 1.0;
        case 7:  return 4.0;
        case 8:  return 16.0;
        case 9:  return 64.0;
        case 10: return 256.0;
        case 11: return 1000.0;
        case 12: return 4000.0;
        case 13: return 16000.0;
        default: return 0.0;
    }
}

typedef struct {
    bool valid;
    int pdu_session_id;
    int msg_type;
    int qci;
    int qci2;
    double dl_mbps;
    double ul_mbps;
    int dl_unit;
    int ul_unit;
    uint64_t diag_ts;
    char dnn[64];
    char source[32];
} AmbrInfo;

static void json_escape_str(FILE *fp, const char *s) {
    fputc('"', fp);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', fp); fputc(*p, fp); }
        else if (*p >= 0x20 && *p < 0x7f) fputc(*p, fp);
        else if (*p >= 0x80) fputc(*p, fp);
    }
    fputc('"', fp);
}

static void decode_apn_labels(const uint8_t *tbody, int tlen, char *out_buf, size_t out_sz) {
    if (!out_buf || out_sz == 0) return;
    out_buf[0] = '\0';
    if (!tbody || tlen <= 0) return;
    size_t di = 0;
    int ti = 0;
    while (ti < tlen && di + 2 < out_sz) {
        int lbl = tbody[ti++];
        if (lbl <= 0 || ti + lbl > tlen) {
            /* Fallback if carrier encoded plain ASCII without length prefix */
            if (di == 0) {
                for (int k = 0; k < tlen && di + 1 < out_sz; k++) {
                    uint8_t ch = tbody[k];
                    if (ch >= 0x21 && ch < 0x7f) out_buf[di++] = (char)ch;
                }
            }
            break;
        }
        size_t prev_di = di;
        if (di > 0) out_buf[di++] = '.';
        for (int c = 0; c < lbl; c++) {
            uint8_t ch = tbody[ti++];
            if (ch < 0x20 || ch >= 0x7f) continue;
            if (di + 1 < out_sz)
                out_buf[di++] = (char)ch;
        }
        if (prev_di > 0 && di == prev_di + 1)
            di = prev_di;
    }
    out_buf[di] = '\0';
}

static bool parse_5gsm_nas_blob(const uint8_t *p, int len, AmbrInfo *out) {
    if (!p || !out || len < 0x1a)
        return false;
    /* Match zte_topsw_data 0x25d4c..0x25ef0 layout (0xB800 5GSM OTA) */
    uint8_t msg_type = p[0x16];
    if (msg_type != 0xC2) /* PDU SESSION ESTABLISHMENT ACCEPT */
        return false;

    uint64_t ts = 0;
    memcpy(&ts, p + 0x04, 8);

    int rules_len = ((int)p[0x18] << 8) | p[0x19];
    int idx2 = rules_len + 0x1a;
    if (idx2 + 7 > len)
        return false;
    int ambr_len = p[idx2];
    if (ambr_len < 6 || idx2 + 1 + ambr_len > len)
        return false;

    const uint8_t *ambr = p + idx2;
    int dl_unit = ambr[1];
    int dl_val  = ((int)ambr[2] << 8) | ambr[3];
    int ul_unit = ambr[4];
    int ul_val  = ((int)ambr[5] << 8) | ambr[6];

    double dl = (double)dl_val * ambr_unit_to_mbps_factor(dl_unit);
    double ul = (double)ul_val * ambr_unit_to_mbps_factor(ul_unit);
    if (dl <= 0.0 && ul <= 0.0)
        return false;

    out->valid = true;
    out->diag_ts = ts;
    out->pdu_session_id = p[0x14] ? p[0x14] : p[0x11];
    out->msg_type = msg_type;
    out->dl_unit = dl_unit;
    out->ul_unit = ul_unit;
    out->dl_mbps = floor(dl * 100.0 + 0.5) / 100.0;
    out->ul_mbps = floor(ul * 100.0 + 0.5) / 100.0;

    /* Extract Default QoS Rule (DQR=1) QFI from mandatory Authorized QoS rules (TS 24.501 §9.11.4.13)
     * as a standardized-5QI fallback when SMF omits explicit 5QI param_id=0x01 (TS 23.501 §5.7.1.2). */
    int rule_fallback_qfi = 0;
    int rule_any_qfi = 0;
    int rpos = 0x1a;
    while (rpos + 3 <= idx2) {
        int rlen = ((int)p[rpos + 1] << 8) | p[rpos + 2];
        const uint8_t *rbody = p + rpos + 3;
        if (rlen <= 0 || rpos + 3 + rlen > idx2) break;
        if (rlen >= 3) {
            int op = (rbody[0] >> 5) & 0x07;
            int dqr = (rbody[0] >> 4) & 0x01;
            if (op == 1 || op == 3 || op == 4 || op == 5) {
                int rqfi = rbody[rlen - 1] & 0x3F;
                if (rqfi >= 1 && rqfi <= 9) {
                    if (dqr && rule_fallback_qfi == 0) rule_fallback_qfi = rqfi;
                    else if (rule_any_qfi == 0) rule_any_qfi = rqfi;
                }
            }
        }
        rpos += 3 + rlen;
    }
    if (rule_fallback_qfi == 0) rule_fallback_qfi = rule_any_qfi;

    /* Scan optional IEs after Session-AMBR for 0x79 (QoS flow descriptions -> 5QI),
     * 0x75 (Mapped EPS bearer contexts -> fallback QCI), and 0x25 (DNN). */
    int mapped_eps_qci = 0;
    int qfd_fallback_qfi = 0;
    int pos = idx2 + 1 + ambr_len;
    while (pos > 0 && pos < len) {
        uint8_t iei = p[pos];
        if ((iei & 0x80) != 0) {
            /* 1-octet TV IE (e.g. 0x8- Always-on PDU session indication, 0xC- Control plane only) */
            pos += 1;
            continue;
        }
        if (iei == 0x59 || iei == 0x56) {
            /* 2-octet TV IE: 0x59 (5GSM cause) or 0x56 (RQ timer value) */
            pos += 2;
            continue;
        }
        if ((iei & 0xF0) == 0x70) {
            /* Type 6 TLV-E: 1-byte IEI + 2-byte big-endian length (0x71, 0x72, 0x75, 0x77, 0x78, 0x79, 0x7B, etc.) */
            if (pos + 3 > len) break;
            int elen = ((int)p[pos + 1] << 8) | p[pos + 2];
            const uint8_t *ebody = p + pos + 3;
            if (pos + 3 + elen > len) break;
            if (iei == 0x75 && elen >= 4) {
                /* 3GPP TS 24.501 §9.11.4.8 Mapped EPS bearer contexts -> param 0x01 (Mapped EPS QoS -> QCI) */
                int epos = 0;
                while (epos + 4 <= elen) {
                    int clen = ((int)ebody[epos + 1] << 8) | ebody[epos + 2];
                    if (clen < 1 || epos + 3 + clen > elen) break;
                    int num_ep = ebody[epos + 3] & 0x07;
                    int ppos = epos + 4;
                    int cend = epos + 3 + clen;
                    for (int pi = 0; pi < num_ep && ppos + 2 <= cend; pi++) {
                        uint8_t ptype = ebody[ppos];
                        uint8_t plen = ebody[ppos + 1];
                        ppos += 2;
                        if (ppos + plen > cend) break;
                        if (ptype == 0x01 && plen >= 1) {
                            int eqci = ebody[ppos];
                            if (eqci >= 1 && eqci <= 254 && mapped_eps_qci == 0)
                                mapped_eps_qci = eqci;
                        }
                        ppos += plen;
                    }
                    epos += 3 + clen;
                }
            } else if (iei == 0x79 && elen >= 3) {
                /* Structured 3GPP 24.501 §9.11.4.12 QoS flow descriptions */
                int qpos = 0;
                while (qpos + 3 <= elen) {
                    int qfi = ebody[qpos] & 0x3F;
                    int num_params = ebody[qpos + 2] & 0x3F;
                    bool flow_has_5qi = false;
                    qpos += 3;
                    for (int pi = 0; pi < num_params && qpos + 2 <= elen; pi++) {
                        uint8_t pid = ebody[qpos];
                        uint8_t plen = ebody[qpos + 1];
                        qpos += 2;
                        if (qpos + plen > elen) { qpos = elen; break; }
                        if (pid == 0x01 && plen >= 1) {
                            int qi = ebody[qpos];
                            if (qi >= 1 && qi <= 254) {
                                flow_has_5qi = true;
                                if (out->qci == 0) out->qci = qi;
                                else if (out->qci2 == 0 && qi != out->qci) out->qci2 = qi;
                            }
                        }
                        qpos += plen;
                    }
                    if (!flow_has_5qi && qfi >= 1 && qfi <= 9 && qfd_fallback_qfi == 0)
                        qfd_fallback_qfi = qfi;
                }
            }
            pos += 3 + elen;
        } else {
            /* Standard TLV: 1-byte IEI + 1-byte length */
            if (pos + 2 > len) break;
            int tlen = p[pos + 1];
            const uint8_t *tbody = p + pos + 2;
            if (pos + 2 + tlen > len) break;
            if (iei == 0x25 && tlen >= 1 && tlen < 62) {
                decode_apn_labels(tbody, tlen, out->dnn, sizeof(out->dnn));
            }
            pos += 2 + tlen;
        }
    }
    if (out->qci == 0) {
        if (mapped_eps_qci > 0) out->qci = mapped_eps_qci;
        else if (qfd_fallback_qfi > 0) out->qci = qfd_fallback_qfi;
        else if (rule_fallback_qfi > 0) out->qci = rule_fallback_qfi;
    }
    snprintf(out->source, sizeof(out->source), "zte_qmi_5g_live");
    return true;
}

static double lte_apn_ambr_mbps(uint8_t base_b, uint8_t ext_b, uint8_t ext2_b) {
    /* 3GPP TS 24.301 §9.9.4.2 APN-AMBR */
    double base_kbps = 0.0;
    if (base_b >= 1 && base_b <= 0x3F)
        base_kbps = (double)base_b;
    else if (base_b >= 0x40 && base_b <= 0x7F)
        base_kbps = (double)((base_b - 0x38) * 8);
    else if (base_b >= 0x80 && base_b <= 0xFE)
        base_kbps = (double)((base_b - 0x77) * 64);

    double mbps = base_kbps / 1000.0;
    if (ext_b >= 1 && ext_b <= 0x4A)
        mbps = (double)(8600 + (int)ext_b * 100) / 1000.0;
    else if (ext_b >= 0x4B && ext_b <= 0xBA)
        mbps = (double)((int)ext_b - 0x3A);
    else if (ext_b >= 0xBB && ext_b <= 0xFA)
        mbps = (double)(((int)ext_b - 0x7A) * 2);

    if (ext2_b >= 1 && ext2_b <= 0xFE)
        mbps += (double)ext2_b * 256.0;

    return mbps;
}

static bool parse_lte_esm_blob(const uint8_t *p, int len, AmbrInfo *out) {
    /* Match zte_topsw_data 0x264dc..0x26920 (0xB0E2 LTE ESM 0xC1 Activate Default EPS Bearer) */
    if (!p || !out || len < 0x14)
        return false;
    uint8_t msg_type = p[0x12];
    if (msg_type != 0xC1)
        return false;

    uint64_t ts = 0;
    memcpy(&ts, p + 0x04, 8);

    int ebi = (p[0x10] >> 4) & 0x0F;
    int qlen = p[0x13];
    if (qlen < 1 || qlen > len - 0x14 - 1)
        return false;
    int qci = p[0x14];

    int pos = 0x14 + qlen;
    int apn_len = p[pos++];
    if (apn_len > len - pos - 1)
        return false;
    decode_apn_labels(p + pos, apn_len, out->dnn, sizeof(out->dnn));
    pos += apn_len;

    /* PDN address LV */
    if (pos >= len) return false;
    int pdn_len = p[pos++];
    if (pdn_len == 0 || pdn_len > len - pos) return false;
    pos += pdn_len;

    double dl = 0.0, ul = 0.0;
    while (pos < len) {
        uint8_t iei = p[pos];
        if ((iei & 0x80) != 0) {
            pos += 1;
            continue;
        }
        if (iei == 0x32 || iei == 0x58) {
            /* 2-octet TV IEs (Negotiated LLC SAPI / ESM cause) */
            pos += 2;
            continue;
        }
        if ((iei & 0xF0) == 0x70) {
            if (pos + 3 > len) break;
            int elen = ((int)p[pos + 1] << 8) | p[pos + 2];
            pos += 3 + elen;
            continue;
        }
        if (pos + 2 > len) break;
        int tlen = p[pos + 1];
        const uint8_t *tbody = p + pos + 2;
        if (pos + 2 + tlen > len) break;
        if (iei == 0x5E && tlen >= 2) {
            uint8_t b_dl = tbody[0], b_ul = tbody[1];
            uint8_t e_dl = (tlen >= 4) ? tbody[2] : 0;
            uint8_t e_ul = (tlen >= 4) ? tbody[3] : 0;
            uint8_t e2_dl = (tlen >= 6) ? tbody[4] : 0;
            uint8_t e2_ul = (tlen >= 6) ? tbody[5] : 0;
            dl = lte_apn_ambr_mbps(b_dl, e_dl, e2_dl);
            ul = lte_apn_ambr_mbps(b_ul, e_ul, e2_ul);
        } else if (iei == 0x5F && tlen >= 6) {
            /* 3GPP TS 24.301 §9.9.4.26 Extended APN-AMBR (used on 5G NSA / high-rate LTE) */
            double edl = (double)(((int)tbody[1] << 8) | tbody[2]) * ambr_unit_to_mbps_factor(tbody[0]);
            double eul = (double)(((int)tbody[4] << 8) | tbody[5]) * ambr_unit_to_mbps_factor(tbody[3]);
            if (edl > 0.0 || eul > 0.0) {
                dl = edl;
                ul = eul;
            }
        }
        pos += 2 + tlen;
    }

    if (qci <= 0 && dl <= 0.0 && ul <= 0.0)
        return false;

    out->valid = true;
    out->diag_ts = ts;
    out->pdu_session_id = ebi > 0 ? ebi : 5;
    out->msg_type = msg_type;
    out->qci = qci;
    out->dl_mbps = floor(dl * 100.0 + 0.5) / 100.0;
    out->ul_mbps = floor(ul * 100.0 + 0.5) / 100.0;
    snprintf(out->source, sizeof(out->source), "zte_qmi_lte_live");
    return true;
}

/* Decoded B31 vendor response, payload at +8 and result at +0x404.
 * Keep the firmware's smaller zlog payload ceiling at the zlog call sites. */
static bool zte_response_ok(int rc, const uint8_t *resp, size_t size) {
    return !rc && resp && size >= 0x406 && !resp[0x404] && !resp[0x405];
}

static int zte_response_len(int rc, const uint8_t *resp, size_t size) {
    if (!zte_response_ok(rc, resp, size)) return -1;
    uint32_t n = get_le32(resp + 4);
    if (n > size - 8 || n > 0x404 - 8) return -1;
    return (int)n;
}

static int zte_clear_zlog_cli(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send);

static int zte_arm_zlog_ids_cli(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send,
                                const uint16_t *ids, size_t count) {
    if (!ids || count == 0 || count > 64) return -1;
    /* MPSS appends listeners. Never append if the reset failed. */
    if (zte_clear_zlog_cli(cli, fn_send) != 0) return -1;
    uint8_t req[0x408];
    uint8_t resp[0x40c];
    memset(req, 0, sizeof(req));
    memset(resp, 0, sizeof(resp));
    /* Exact layout from zte_topsw_data: subcmd 0x12, buflen 0x400,
     * byte 8 is the log count, followed by unaligned uint16 LE log IDs. */
    uint32_t subcmd = 0x12;
    uint32_t buflen = 0x400;
    memcpy(req + 0, &subcmd, 4);
    memcpy(req + 4, &buflen, 4);
    req[8] = (uint8_t)count;
    for (size_t i = 0; i < count; i++)
        memcpy(req + 9 + i * 2, &ids[i], 2);
    int rc = fn_send(cli, 0x000D, req, 0x408, resp, 0x40c, 4000);
    return zte_response_ok(rc, resp, sizeof(resp)) ? 0 : -1;
}

static int zte_clear_zlog_cli(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send) {
    uint8_t req[0x408];
    uint8_t resp[0x40c];
    memset(req, 0, sizeof(req));
    memset(resp, 0, sizeof(resp));
    uint32_t subcmd = 0x12;
    uint32_t buflen = 0x400;
    memcpy(req + 0, &subcmd, 4);
    memcpy(req + 4, &buflen, 4);
    req[8] = 0;
    int rc = fn_send(cli, 0x000D, req, 0x408, resp, 0x40c, 4000);
    return zte_response_ok(rc, resp, sizeof(resp)) ? 0 : -1;
}

static int zte_arm_zlog_switch_cli(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send) {
    /* Preserve the stock AMBR sources whenever a signalling capture is not active. */
    const uint16_t ids[2] = { 0xB800, 0xB0E2 };
    return zte_arm_zlog_ids_cli(cli, fn_send, ids, 2);
}

#ifndef SIG_CAPTURE_LOCK
#define SIG_CAPTURE_LOCK   "/tmp/u60-signaling.lock"
#endif
#define SIG_CLIENT_ACTIVE  "/tmp/u60-signaling.active"

static int open_control_lock(const char *path) {
    struct stat st;
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
                    st.st_nlink != 1 || fchmod(fd, 0600))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int open_capture_lock(void) { return open_control_lock(SIG_CAPTURE_LOCK); }

/* Both users of DIAG_CALLBACK_MODE must hold this lock until deinit. */
static int lock_diag_callback(void) {
    int fd = open_control_lock("/tmp/u60-diag-callback.lock");
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int zte_arm_ambr_if_idle(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send) {
    /* The capture's mask already includes both AMBR IDs. An independent
     * AMBR refresh must not replace it while the capture holds this lock. */
    int fd = open_capture_lock();
    if (fd < 0) return -1;
    int rc;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
        rc = zte_arm_zlog_switch_cli(cli, fn_send);
    else
        rc = errno == EWOULDBLOCK ? 0 : -1;
    close(fd);
    return rc;
}

static int zte_disarm_ambr_if_idle(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send) {
    /* Clear MPSS 0xB800/0xB0E2 OTA zlog push capture during screen-off sleep unless live capture holds lock */
    int fd = open_capture_lock();
    if (fd < 0) return -1;
    int rc;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
        rc = zte_clear_zlog_cli(cli, fn_send);
    else
        rc = errno == EWOULDBLOCK ? 0 : -1;
    close(fd);
    return rc;
}

static int cmd_arm_ambr(void) {
    QmiContext qmi = {0};
    char err[256] = {0};

    if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                         1, 3, 5, &qmi, err, sizeof(err)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\"}\n", err);
        return 1;
    }
    int r = zte_arm_ambr_if_idle(qmi.client, qmi.send);
    close_qmi_service(&qmi);
    printf("{\"ok\":%s}\n", r == 0 ? "true" : "false");
    return r == 0 ? 0 : 1;
}

static int cmd_disarm_ambr(void) {
    QmiContext qmi = {0};
    char err[256] = {0};

    if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                         1, 3, 5, &qmi, err, sizeof(err)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\"}\n", err);
        return 1;
    }
    int r = zte_disarm_ambr_if_idle(qmi.client, qmi.send);
    close_qmi_service(&qmi);
    printf("{\"ok\":%s}\n", r == 0 ? "true" : "false");
    return r == 0 ? 0 : 1;
}

static bool is_ims_dnn(const char *dnn) {
    if (!dnn || !dnn[0]) return false;
    static const char *const non_data[] = {
        "ims", "ctims", "cmims", "cuims", "sos", "emergency", "xcap", "hos"
    };
    size_t lbl_len = 0;
    while (dnn[lbl_len] && dnn[lbl_len] != '.') lbl_len++;
    for (size_t i = 0; i < sizeof(non_data) / sizeof(non_data[0]); i++) {
        size_t nlen = strlen(non_data[i]);
        if (lbl_len == nlen && strncasecmp(dnn, non_data[i], nlen) == 0)
            return true;
    }
    return false;
}

/* Higher ranks win even if a less specific slot has a newer modem timestamp. */
static int ambr_dnn_rank(const AmbrInfo *info) {
    if (is_ims_dnn(info->dnn)) return 0;
    return info->dnn[0] ? 2 : 1;
}

static bool ambr_prefer(const AmbrInfo *cand, unsigned slot, const AmbrInfo *best,
                        unsigned best_slot) {
    if (!cand->valid) return false;
    if (!best->valid) return true;
    int rank = ambr_dnn_rank(cand), other = ambr_dnn_rank(best);
    if (rank != other) return rank > other;
    if (cand->diag_ts != best->diag_ts) return cand->diag_ts > best->diag_ts;
    if ((cand->qci > 0) != (best->qci > 0)) return cand->qci > 0;
    return slot < best_slot;
}

static int cmd_ambr(void) {
    /* Only use the stock AMBR cache pairs below. req[10] is a modem-internal
     * slot index, not a PDU Session ID; probing arbitrary indices is unsafe.
     * The type-0 latest-record slot used by live signaling is not an AMBR cache. */
    static const struct { uint16_t id; uint8_t type; } slots[] = {
        {0xB800, 1}, {0xB800, 2}, {0xB0E2, 5}
    };
    AmbrInfo info = {0};
    unsigned best_slot = 0;
    QmiContext qmi = {0};
    char err[256] = {0};
    if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                         1, 3, 5, &qmi, err, sizeof(err)) == 0) {
        bool all_empty = true;
        for (unsigned i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
            uint8_t req[0x408] = {0}, resp[0x40c] = {0};
            int off = 0;
            put_le32(req, &off, 0x13);
            put_le32(req, &off, 0x400);
            req[8] = (uint8_t)slots[i].id;
            req[9] = (uint8_t)(slots[i].id >> 8);
            req[10] = slots[i].type;
            int rc = qmi.send(qmi.client, 0x000D, req, sizeof(req), resp, sizeof(resp), 3000);
            int n = zte_response_len(rc, resp, sizeof(resp));
            if (n != 0) all_empty = false;
            if (n < 12 || n > 0x3f8 || resp[10] != req[8] || resp[11] != req[9]) continue;
            AmbrInfo cand = {0};
            bool parsed = slots[i].id == 0xB800 ? parse_5gsm_nas_blob(resp + 8, n, &cand)
                                                : parse_lte_esm_blob(resp + 8, n, &cand);
            if (parsed && ambr_prefer(&cand, i, &info, best_slot)) {
                info = cand;
                best_slot = i;
            }
        }
        if (all_empty) zte_arm_ambr_if_idle(qmi.client, qmi.send);
        close_qmi_service(&qmi);
    }

    /* NOTE: Never read /proc/1/root/data/logfs/key.log — that static stock-firmware
     * file belongs to whatever old SIM was booted in stock OS and causes stale
     * QCI/AMBR carry-over across SIM hot-swaps! */

    const char *kind = !info.valid || !info.dnn[0] ? "unknown" :
                       is_ims_dnn(info.dnn) ? "ims" : "data";
    if (info.valid && is_ims_dnn(info.dnn)) memset(&info, 0, sizeof(info));
    printf("{\"metrics_valid\":%s,\"dnn_kind\":\"%s\",", info.valid ? "true" : "false", kind);
    printf("\"ok\":%s,\"qci\":%d,\"qci2\":%d,\"dl_mbps\":%.2f,\"ul_mbps\":%.2f,"
           "\"pdu_session_id\":%d,\"dnn\":",
           info.valid ? "true" : "false",
           info.qci, info.qci2, info.dl_mbps, info.ul_mbps,
           info.pdu_session_id);
    json_escape_str(stdout, info.dnn);
    printf(",\"diag_ts\":\"%016llx\",\"source\":\"%s\"}\n",
           (unsigned long long)info.diag_ts,
           info.source[0] ? info.source : "none");
    return 0;
}

static void print_json_opt_tenth(int32_t v10, int32_t min10, int32_t max10, bool allow_zero) {
    if ((!allow_zero && v10 == 0) || v10 <= min10 || v10 > max10)
        printf("null");
    else
        printf("%.1f", v10 / 10.0);
}

static void print_hex_bytes(const uint8_t *buf, size_t len) {
    putchar('"');
    for (size_t i = 0; i < len; i++)
        printf("%02x", buf[i]);
    putchar('"');
}

/* -------------------- 1b. Live 5G NR & 4G LTE Carrier Aggregation (SCCs) -------------------- */
static int cmd_ca_info(bool dump_raw) {
    static const int nr_bw_tbl[17] = {
        5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 60, 70, 80, 90, 100, 200, 400
    };
    QmiContext qmi = {0};
    char err[256] = {0};

    if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                         1, 3, 5, &qmi, err, sizeof(err)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\",\"nr_sccs\":[],\"lte_sccs\":[]}\n", err);
        return 0;
    }

    uint8_t req[0x408];
    uint8_t resp_nr[0x40c];
    uint8_t resp_lte[0x40c];

    /* 1. NR5G CA (msg 0x000B, subcmd 0x24 = 36, 139-byte payload at resp + 0x08)
     * Exact Stock B31 struct layout (verified against zte_topsw_nwinfo 0x37728 & 0x1e580):
     *   0x00: uint32_t pcc_band
     *   0x04: uint32_t pcc_arfcn
     *   0x08: int16_t  pcc_rsrp10, 0x0a: pcc_rsrq10, 0x0c: pcc_sinr10, 0x0e: pcc_rssi10
     *   0x10: uint32_t scc_band[5]   (20B)
     *   0x24: uint32_t scc_arfcn[5]  (20B)
     *   0x38: int16_t  scc_rsrp10[5] (10B, 0.1 dBm)
     *   0x42: int16_t  scc_rsrq10[5] (10B, 0.1 dB)
     *   0x4c: int16_t  scc_sinr10[5] (10B, 0.1 dB)
     *   0x56: int16_t  scc_rssi10[5] (10B, 0.1 dBm)
     *   0x60: uint16_t scc_pci[5]    (10B)
     *   0x74: uint8_t  scc_idx[5]    (5B)
     *   0x79: uint8_t  scc_state[5]  (5B: 1=deactivated, 2=activated)
     *   0x7e: uint8_t  scc_bw_enum[5](5B)
     *   0x85: uint8_t  scc_ul_cfg[5] (5B)
     *   0x8a: uint8_t  scc_num       (1B)
     */
    memset(req, 0, sizeof(req));
    memset(resp_nr, 0, sizeof(resp_nr));
    uint32_t subcmd = 0x24;
    memcpy(req, &subcmd, 4);
    int rc_nr = qmi.send(qmi.client, 0x000B, req, 0x408, resp_nr, 0x40c, 2500);
    int rlen_nr = zte_response_len(rc_nr, resp_nr, sizeof(resp_nr));

    int16_t nr_pcc_rssi10 = 0;
    if (rlen_nr >= 0x8b)
        memcpy(&nr_pcc_rssi10, resp_nr + 0x08 + 0x0e, 2);

    printf("{\"ok\":true,\"nr_pcc_rssi\":");
    print_json_opt_tenth(nr_pcc_rssi10, -1200, -200, false);
    printf(",\"nr_sccs\":[");
    int nr_emitted = 0;
    if (rlen_nr >= 0x8b) {
        const uint8_t *p = resp_nr + 0x08;
        int scc_num = p[0x8a];
        if (scc_num > 5) scc_num = 5;
        for (int i = 0; i < scc_num; i++) {
            uint32_t band = 0, arfcn = 0;
            uint16_t pci = 0;
            int16_t rsrp10 = 0, rsrq10 = 0, sinr10 = 0, rssi10 = 0;
            memcpy(&band,   p + 0x10 + i * 4, 4);
            memcpy(&arfcn,  p + 0x24 + i * 4, 4);
            memcpy(&rsrp10, p + 0x38 + i * 2, 2);
            memcpy(&rsrq10, p + 0x42 + i * 2, 2);
            memcpy(&sinr10, p + 0x4c + i * 2, 2);
            memcpy(&rssi10, p + 0x56 + i * 2, 2);
            memcpy(&pci,    p + 0x60 + i * 2, 2);
            uint8_t state   = p[0x79 + i];
            uint8_t bw_enum = p[0x7e + i];
            uint8_t ul_cfg  = p[0x85 + i];
            int bw_mhz = (bw_enum <= 16) ? nr_bw_tbl[bw_enum] : 0;
            bool sig_present = (rsrp10 > -1400 && rsrp10 != 0) || (rssi10 > -1200 && rssi10 != 0);
            if (band > 0 && band < 512 && state > 0) {
                if (nr_emitted++) putchar(',');
                printf("{\"rat\":\"5gnr\",\"band\":\"n%u\",\"arfcn\":%u,\"pci\":%u,"
                       "\"bandwidth_mhz\":%d,\"state\":%u,\"ul\":%u,\"rsrp\":",
                       band, arfcn, pci, bw_mhz, state, ul_cfg);
                if (sig_present)
                    print_json_opt_tenth(rsrp10, -1400, -250, false);
                else if (rsrp10 == -1400)
                    printf("-140.0");
                else
                    printf("null");
                printf(",\"rsrq\":");
                print_json_opt_tenth(sig_present ? rsrq10 : 0, -430, -10, false);
                printf(",\"sinr\":");
                if (!sig_present || sinr10 <= -230 || sinr10 > 500)
                    printf("null");
                else
                    printf("%.1f", sinr10 / 10.0);
                printf(",\"rssi\":");
                print_json_opt_tenth(sig_present ? rssi10 : 0, -1200, -200, false);
                putchar('}');
            }
        }
    }
    printf("],\"lte_sccs\":[");

    /* 2. LTE CA (msg 0x000B, subcmd 0x25 = 37, 181-byte payload at resp + 0x08)
     * Exact Stock B31 struct layout (verified against zte_topsw_nwinfo 0x36f74):
     *   0x00: int32_t  scc_rsrp10[6] (24B, 0.1 dBm)
     *   0x18: int32_t  scc_rsrq10[6] (24B, 0.1 dB)
     *   0x30: int32_t  scc_rssi10[6] (24B, 0.1 dBm)
     *   0x48: int32_t  scc_sinr10[6] (24B, 0.1 dB)
     *   0x60: uint8_t  scc_num
     *   0x67: uint8_t  scc_state[6]
     *   0x6d: uint8_t  scc_ul_cfg[6]
     *   0x73: uint32_t scc_band[6]
     *   0x8b: uint32_t scc_earfcn[6]
     *   0xa3: uint16_t scc_pci[6]
     *   0xaf: uint8_t  scc_rbs[6]
     */
    memset(req, 0, sizeof(req));
    memset(resp_lte, 0, sizeof(resp_lte));
    subcmd = 0x25;
    memcpy(req, &subcmd, 4);
    int rc_lte = qmi.send(qmi.client, 0x000B, req, 0x408, resp_lte, 0x40c, 2500);
    int rlen_lte = zte_response_len(rc_lte, resp_lte, sizeof(resp_lte));

    int lte_emitted = 0;
    if (rlen_lte >= 0xb5) {
        const uint8_t *p = resp_lte + 0x08;
        int scc_num = p[0x60];
        if (scc_num > 6) scc_num = 6;
        for (int i = 0; i < scc_num; i++) {
            uint32_t band = 0, earfcn = 0;
            uint16_t pci = 0;
            int32_t rsrp10 = 0, rsrq10 = 0, rssi10 = 0, sinr10 = 0;
            uint8_t state = p[0x67 + i];
            uint8_t ul_cfg = p[0x6d + i];
            uint8_t rbs = p[0xaf + i];
            memcpy(&rsrp10, p + 0x00 + i * 4, 4);
            memcpy(&rsrq10, p + 0x18 + i * 4, 4);
            memcpy(&rssi10, p + 0x30 + i * 4, 4);
            memcpy(&sinr10, p + 0x48 + i * 4, 4);
            memcpy(&band,   p + 0x73 + i * 4, 4);
            memcpy(&earfcn, p + 0x8b + i * 4, 4);
            memcpy(&pci,    p + 0xa3 + i * 2, 2);
            int bw_mhz = (rbs == 6) ? 1 : (rbs / 5);
            bool sig_present = (rsrp10 > -1400 && rsrp10 != 0) || (rssi10 > -1200 && rssi10 != 0);
            if (band > 0 && band < 260 && state > 0) {
                if (lte_emitted++) putchar(',');
                printf("{\"rat\":\"lte\",\"band\":\"B%u\",\"arfcn\":%u,\"pci\":%u,"
                       "\"bandwidth_mhz\":%d,\"state\":%u,\"ul\":%u,\"rsrp\":",
                       band, earfcn, pci, bw_mhz, state, ul_cfg);
                if (sig_present)
                    print_json_opt_tenth(rsrp10, -1400, -250, false);
                else if (rsrp10 == -1400)
                    printf("-140.0");
                else
                    printf("null");
                printf(",\"rsrq\":");
                print_json_opt_tenth(sig_present ? rsrq10 : 0, -430, -10, false);
                printf(",\"sinr\":");
                if (!sig_present || sinr10 <= -230 || sinr10 > 500)
                    printf("null");
                else
                    printf("%.1f", sinr10 / 10.0);
                printf(",\"rssi\":");
                print_json_opt_tenth(sig_present ? rssi10 : 0, -1200, -200, false);
                putchar('}');
            }
        }
    }
    if (dump_raw) {
        printf("],\"nr_raw_len\":%u,\"nr_raw\":", (unsigned)(rlen_nr > 0 ? rlen_nr : 0));
        print_hex_bytes(resp_nr + 0x08, rlen_nr <= 0 ? 0 : rlen_nr < 0x8b ? rlen_nr : 0x8b);
        printf(",\"lte_raw_len\":%u,\"lte_raw\":", (unsigned)(rlen_lte > 0 ? rlen_lte : 0));
        print_hex_bytes(resp_lte + 0x08, rlen_lte <= 0 ? 0 : rlen_lte < 0xb5 ? rlen_lte : 0xb5);
        printf("}\n");
    } else {
        printf("]}\n");
    }

    close_qmi_service(&qmi);
    return 0;
}

/* -------------------- 2 & 3. LTE / NR5G Cell Lock via QMI NAS -------------------- */
static uint32_t infer_nr_band(uint32_t arfcn);
static uint32_t infer_lte_band(uint32_t earfcn);

static uint32_t nr_band_default_scs_enum(uint32_t band, uint32_t arfcn) {
    /* Exact vendor/3GPP band->SCS enum mapping (0=15kHz, 1=30kHz, 2=60kHz, 3=120kHz) */
    if (band >= 257) return 3;
    switch (band) {
        case 38: case 39: case 40: case 41: case 46: case 48:
        case 50: case 51: case 52: case 53: case 77: case 78: case 79:
            return 1; /* 30 kHz TDD */
        case 1: case 2: case 3: case 5: case 7: case 8: case 12: case 13:
        case 14: case 18: case 20: case 25: case 26: case 28: case 65:
        case 66: case 70: case 71: case 74:
            return 0; /* 15 kHz FDD */
        default:
            return (arfcn >= 460000) ? 1 : 0;
    }
}

static int cmd_cell_lock_lte(bool lock, uint16_t pci, uint32_t earfcn) {
    QmiContext qmi = {0};
    char err[256] = {0};

    if (open_qmi_service("libqmiservices.so", "nas_get_service_object_internal_v01",
                         1, 409, 6, &qmi, err, sizeof(err)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\"}\n", err);
        return 1;
    }

    /* Exact 0x1e8-byte struct from zte_topsw_nwinfo 0x3d43c..0x3d5c8 & CDM 0x2d390..0x2d428 */
    uint8_t req[0x1e8];
    uint8_t resp[16];
    memset(req, 0, sizeof(req));
    memset(resp, 0, sizeof(resp));

    uint32_t count = lock ? 1U : 0U;
    memcpy(req + 0x00, &count, 4);
    if (lock) {
        memcpy(req + 0x04, &pci, 2);
        memcpy(req + 0x08, &earfcn, 4);
    }
    req[0x1e4] = 1;
    req[0x1e5] = 1;

    int rc = qmi.send(qmi.client, 0x00D8, req, 0x1e8, resp, 8, 5000);
    uint32_t qres = 0, qerr = 0;
    memcpy(&qres, resp + 0, 4);
    memcpy(&qerr, resp + 4, 4);

    close_qmi_service(&qmi);

    if (rc != 0 || qres != 0) {
        printf("{\"ok\":false,\"rc\":%d,\"qmi_result\":%u,\"qmi_error\":%u}\n", rc, qres, qerr);
        return 1;
    }
    uint32_t band = lock ? infer_lte_band(earfcn) : 0;
    printf("{\"ok\":true,\"rat\":\"LTE\",\"locked\":%s,\"pci\":%u,\"earfcn\":%u,\"band\":%u}\n",
           lock ? "true" : "false", pci, earfcn, band);
    return 0;
}

static int cmd_cell_lock_nr(bool lock, uint16_t pci, uint32_t arfcn, uint32_t scs_khz, uint32_t explicit_band) {
    QmiContext qmi = {0};
    char err[256] = {0};

    uint32_t band = 0;
    uint32_t scs_enum = 1;
    uint32_t eff_scs_khz = scs_khz;

    if (lock) {
        band = (explicit_band >= 1 && explicit_band <= 512) ? explicit_band : infer_nr_band(arfcn);
        if (band == 0) band = 41; /* safe fallback if non-standard test ARFCN */

        /* Enforce 3GPP SSB SCS legality on Sub-1G FDD bands (n5/n8/n20/n28 only support 15 kHz) */
        if (band == 5 || band == 8 || band == 20 || band == 28) {
            scs_enum = 0;
            eff_scs_khz = 15;
        } else if (scs_khz == 15) {
            scs_enum = 0;
        } else if (scs_khz == 30) {
            scs_enum = 1;
        } else if (scs_khz == 60) {
            scs_enum = 2;
        } else if (scs_khz == 120) {
            scs_enum = 3;
        } else {
            scs_enum = nr_band_default_scs_enum(band, arfcn);
            eff_scs_khz = (scs_enum == 0) ? 15 : ((scs_enum == 1) ? 30 : ((scs_enum == 2) ? 60 : 120));
        }
    }

    if (open_qmi_service("libqmiservices.so", "nas_get_service_object_internal_v01",
                         1, 409, 6, &qmi, err, sizeof(err)) == 0) {
        uint8_t req[0xd68];
        uint8_t resp[16];
        memset(req, 0, sizeof(req));
        memset(resp, 0, sizeof(resp));

        if (!lock) {
            uint32_t lock_type = 2;
            memcpy(req + 0x00, &lock_type, 4);
            req[0x04] = 1;
        } else {
            uint32_t lock_type = 0;
            uint64_t bmask[8] = {0};
            bmask[(band - 1) / 64] |= (1ULL << ((band - 1) % 64));
            memcpy(req + 0x00, &lock_type, 4);
            req[0x04] = 1;
            memcpy(req + 0x08, &pci, 2);
            memcpy(req + 0x0c, &scs_enum, 4);
            memcpy(req + 0x10, &arfcn, 4);
            memcpy(req + 0x18, bmask, sizeof(bmask));
        }

        int rc = qmi.send(qmi.client, 0x010E, req, 0xd68, resp, 8, 5000);
        uint32_t qres = 0, qerr = 0;
        memcpy(&qres, resp + 0, 4);
        memcpy(&qerr, resp + 4, 4);

        if (lock && (rc != 0 || qres != 0) && explicit_band == 0 && band == 78) {
            uint64_t bmask77[8] = {0};
            bmask77[(77 - 1) / 64] |= (1ULL << ((77 - 1) % 64));
            memcpy(req + 0x18, bmask77, sizeof(bmask77));
            memset(resp, 0, sizeof(resp));
            rc = qmi.send(qmi.client, 0x010E, req, 0xd68, resp, 8, 5000);
            memcpy(&qres, resp + 0, 4);
            memcpy(&qerr, resp + 4, 4);
            if (rc == 0 && qres == 0) band = 77;
        }

        close_qmi_service(&qmi);

        if (rc == 0 && qres == 0) {
            if (!lock) {
                /* Match zte_topsw_nwinfo 0x3f80c..0x3f824: also clear vendor pci_lock_info EFS via 0x000B req_id=0x23 */
                QmiContext zte2 = {0};
                char zerr2[128] = {0};
                if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                                     1, 3, 5, &zte2, zerr2, sizeof(zerr2)) == 0) {
                    uint8_t zreq2[0x408] = {0}, zresp2[0x40c] = {0};
                    uint32_t rid = 0x23U, rlen = 0x14U, cinfo[5] = {4U, 1U, 1U, 1U, 1U};
                    memcpy(zreq2 + 0x00, &rid, 4);
                    memcpy(zreq2 + 0x04, &rlen, 4);
                    memcpy(zreq2 + 0x08, cinfo, sizeof(cinfo));
                    (void)zte2.send(zte2.client, 0x000B, zreq2, sizeof(zreq2), zresp2, sizeof(zresp2), 3000);
                    close_qmi_service(&zte2);
                }
            }
            printf("{\"ok\":true,\"via\":\"qmi_nas\",\"rat\":\"NR5G\",\"locked\":%s,\"pci\":%u,\"arfcn\":%u,\"scs\":%u,\"band\":%u}\n",
                   lock ? "true" : "false", pci, arfcn, eff_scs_khz, band);
            return 0;
        }
    }

    /* Fallback to vendor QMI (QRTR svc 0x100, msg_id=0x000B, req_id=0x23):
     * MPSS handler 0xbc6718d0 writes exact 12-byte /nv/item_files/modem/nr5g/RRC/pci_lock_info
     *   { uint32_t pci, uint32_t arfcn, uint16_t scs_enum, uint16_t (band - 1) }
     * for lock, or unlinks pci_lock_info + pci_lock_info_Subscription01 when {1,1,1,1} is passed. */
    QmiContext zte = {0};
    char zerr[256] = {0};

    if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                         1, 3, 5, &zte, zerr, sizeof(zerr)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\"}\n", zerr);
        return 1;
    }

    uint8_t zreq[0x408];
    uint8_t zresp[0x40c];
    memset(zreq, 0, sizeof(zreq));
    memset(zresp, 0, sizeof(zresp));

    uint32_t req_id = 0x23U;
    uint32_t req_len = 0x14U; /* (4 + 1) * sizeof(uint32_t) = 20 */
    uint32_t cellinfo[5];
    cellinfo[0] = 4U;
    if (lock) {
        cellinfo[1] = (uint32_t)pci;
        cellinfo[2] = arfcn;
        cellinfo[3] = band;        /* 1-based band; MPSS 0xbc6719bc stores (band - 1) */
        cellinfo[4] = eff_scs_khz; /* 15 / 30 / 60 / 120 kHz */
    } else {
        cellinfo[1] = 1U;
        cellinfo[2] = 1U;
        cellinfo[3] = 1U;
        cellinfo[4] = 1U;
    }
    memcpy(zreq + 0x00, &req_id, 4);
    memcpy(zreq + 0x04, &req_len, 4);
    memcpy(zreq + 0x08, cellinfo, sizeof(cellinfo));

    int zrc = zte.send(zte.client, 0x000B, zreq, sizeof(zreq), zresp, sizeof(zresp), 4000);
    uint16_t zqres = 0, zqerr = 0;
    memcpy(&zqres, zresp + 0x404, 2);
    memcpy(&zqerr, zresp + 0x408, 2);

    close_qmi_service(&zte);

    if (zrc != 0 || zqres != 0) {
        printf("{\"ok\":false,\"rc\":%d,\"qmi_result\":%u,\"qmi_error\":%u}\n", zrc, zqres, zqerr);
        return 1;
    }
    printf("{\"ok\":true,\"via\":\"zte_qmi\",\"rat\":\"NR5G\",\"locked\":%s,\"pci\":%u,\"arfcn\":%u,\"scs\":%u,\"band\":%u}\n",
           lock ? "true" : "false", pci, arfcn, eff_scs_khz, band);
    return 0;
}

/* -------------------- 3b. High-Speed Train (HST) Mode via QMI NAS 0x013A -------------------- */
static int cmd_hst_info(void) {
    QmiContext qmi = {0};
    char err[256] = {0};

    if (open_qmi_service("libqmiservices.so", "nas_get_service_object_internal_v01",
                         1, 409, 6, &qmi, err, sizeof(err)) != 0) {
        printf("{\"ok\":false,\"error\":\"%s\"}\n", err);
        return 1;
    }

    /* Exact 1-byte req / 12-byte resp struct from Stock B31 zte_topsw_nwinfo (0x3d2a8 & 0x29c2c):
     * resp[0..3]=result, resp[4..7]=error, resp[8]=lte_valid, resp[9]=lte, resp[10]=nr_valid, resp[11]=nr */
    uint8_t req[1] = {0};
    uint8_t resp[16];
    memset(resp, 0, sizeof(resp));

    int rc = qmi.send(qmi.client, 0x013A, req, 1, resp, 12, 3000);
    uint32_t qres = 0, qerr = 0;
    memcpy(&qres, resp + 0, 4);
    memcpy(&qerr, resp + 4, 4);

    close_qmi_service(&qmi);

    if (rc != 0 || qres != 0) {
        printf("{\"ok\":false,\"rc\":%d,\"qmi_result\":%u,\"qmi_error\":%u}\n", rc, qres, qerr);
        return 1;
    }

    uint8_t lte_valid = resp[8];
    uint8_t lte_val   = resp[9];
    uint8_t nr_valid  = resp[10];
    uint8_t nr_val    = resp[11];
    bool lte_on = (lte_valid == 1 && lte_val != 0);
    bool nr_on  = (nr_valid == 1 && nr_val != 0);
    bool active = lte_on || nr_on;

    printf("{\"ok\":true,\"hst\":%s,\"hst_lte\":%u,\"hst_5g\":%u,\"hst_lte_valid\":%u,\"hst_5g_valid\":%u}\n",
           active ? "true" : "false",
           (unsigned)(lte_on ? lte_val : 0),
           (unsigned)(nr_on ? nr_val : 0),
           (unsigned)lte_valid,
           (unsigned)nr_valid);
    return 0;
}

/* -------------------- diag-router Lifecycle Helper -------------------- */
#include <dirent.h>

static bool is_proc_zombie(const char *pid_str) {
    char spath[300];
    snprintf(spath, sizeof(spath), "/proc/%s/stat", pid_str);
    int fd = open(spath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char sbuf[256];
    ssize_t n = read(fd, sbuf, sizeof(sbuf) - 1);
    close(fd);
    if (n <= 0) return false;
    sbuf[n] = '\0';
    char *rp = strrchr(sbuf, ')');
    if (rp && rp[1] == ' ' && rp[2] == 'Z')
        return true;
    return false;
}

static bool is_diag_router_running(void) {
    DIR *dp = opendir("/proc");
    if (!dp) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(dp)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        if (is_proc_zombie(de->d_name)) continue;
        char cpath[300];
        snprintf(cpath, sizeof(cpath), "/proc/%s/cmdline", de->d_name);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[384];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\0') buf[i] = ' ';
        }
        buf[n] = '\0';
        if (strstr(buf, "/diag-router") != NULL || strncmp(buf, "diag-router", 11) == 0) {
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
}

static bool diag_peer_active(bool neighbors_only) {
    if (!neighbors_only && access("/tmp/mbb_agm_server_ready", F_OK) == 0)
        return true;
    DIR *dp = opendir("/proc");
    if (!dp) return false;
    pid_t self = getpid();
    struct dirent *de;
    bool active = false;
    while ((de = readdir(dp)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        if ((pid_t)atoi(de->d_name) == self) continue;
        if (is_proc_zombie(de->d_name)) continue;
        char cpath[300];
        snprintf(cpath, sizeof(cpath), "/proc/%s/cmdline", de->d_name);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[384];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        if (neighbors_only) {
            /* Also handle an explicit musl loader before the executable. */
            const char *prev = "";
            for (char *arg = buf, *end; arg < buf + n; arg = end + 1) {
                end = memchr(arg, 0, (size_t)(buf + n - arg));
                if (!end) break;
                if (!strcmp(prev, "u60-qmi-diag") && !strcmp(arg, "stream-neighbors")) {
                    active = true;
                    break;
                }
                const char *slash = strrchr(arg, '/');
                prev = slash ? slash + 1 : arg;
            }
            if (active) break;
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\0') buf[i] = ' ';
        }
        buf[n] = '\0';
        if (strstr(buf, "/agm_server") != NULL ||
            strstr(buf, "/csd_server") != NULL ||
            strstr(buf, "/u60-voiced") != NULL ||
            strstr(buf, "/u60-qmi-diag") != NULL) {
            active = true;
            break;
        }
    }
    closedir(dp);
    return active;
}

static pid_t ensure_diag_router(bool *we_started) {
    *we_started = false;
    /* Check if diag-router is already running (even under ld-musl-aarch64.so.1) */
    if (is_diag_router_running())
        return 0;

    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        execl("/proc/1/root/lib/ld-musl-aarch64.so.1",
              "ld-musl-aarch64.so.1",
              "--library-path", "/proc/1/root/usr/lib:/proc/1/root/lib",
              "/proc/1/root/usr/bin/diag-router", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        *we_started = true;
        usleep(700000); /* Let diag-router bind QRTR / UNIX sockets */
    }
    return pid;
}

static void stop_diag_router_if_ours(bool we_started, pid_t pid) {
    if (!we_started || pid <= 0) return;
    /* NEVER kill diag-router if agm_server / csd_server / u60-voiced or another diag client is running,
     * otherwise agm_server's libdiag.so.1 loses its UNIX socket and spins 1 CPU core (25% total CPU)! */
    if (diag_peer_active(false)) {
        waitpid(pid, NULL, WNOHANG);
        return;
    }
    kill(pid, SIGTERM);
    usleep(150000);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
}

/* -------------------- 6. IMEI Modification via DCI EFS -------------------- */
static volatile int g_dci_rsp_ready = 0;
static int g_dci_rsp_len = 0;
static uint8_t g_dci_rsp_buf[DIAG_RSP_MAX];

static void dci_noop_cb(void *b, int l, void *d) { (void)b; (void)l; (void)d; }
static void dci_rsp_cb(void *buf, int len, void *data) {
    (void)data;
    if (!buf || len <= 0) {
        g_dci_rsp_buf[0] = 0;
        g_dci_rsp_len = 0;
        g_dci_rsp_ready = 1;
        return;
    }
    if (len > DIAG_RSP_MAX - 1) len = DIAG_RSP_MAX - 1;
    memmove(g_dci_rsp_buf, buf, (size_t)len);
    g_dci_rsp_buf[len] = 0;
    g_dci_rsp_len = len;
    g_dci_rsp_ready = 1;
}

static bool validate_imei_luhn(const char *s) {
    if (!s || strlen(s) != 15) return false;
    int sum = 0;
    for (int i = 0; i < 15; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
        int d = s[i] - '0';
        if ((i % 2) == 1) {
            d *= 2;
            if (d > 9) d -= 9;
        }
        sum += d;
    }
    return (sum % 10) == 0;
}

static int dci_send_sync(diag_send_dci_async_req_fn fn_send, int client_id,
                         const uint8_t *req, int req_len) {
    g_dci_rsp_ready = 0;
    g_dci_rsp_len = 0;
    memset(g_dci_rsp_buf, 0, sizeof(g_dci_rsp_buf));
    int rc = fn_send(client_id, (void *)req, req_len, g_dci_rsp_buf, DIAG_RSP_MAX, (void *)dci_rsp_cb, NULL);
    if (rc != DIAG_DCI_NO_ERROR)
        return -1;
    for (int i = 0; i < 100 && !g_dci_rsp_ready; i++)
        usleep(50000);
    return g_dci_rsp_ready ? g_dci_rsp_len : -1;
}
static int silence_stdout_begin(void);
static void silence_stdout_end(int saved);
static void efs_close_leaked_fds(diag_send_dci_async_req_fn pSend, int client_id);
static int efs_read_blob(diag_send_dci_async_req_fn pSend, int client_id,
                         const char *path, uint8_t *out, int max_len);

/* ---------------- IMEI / IMEI2 shared helpers ---------------- */
#define IMEI_INI_PATH    "/nvefs/nvconfig.ini"
#define IMEI2_EFS_PATH   "/nvm/context1/550"
#define IMEI2_CACHE_PATH "/data/openwrt-custom/state/imei2.txt"

/* Format a 15-digit IMEI into the QC NV 550 9-byte BCD list: 0x08,0x8A,... */
static void imei_format_par(const char *imei, char *out, size_t out_sz) {
    int pos = 0;
    out[0] = 0;
    pos += snprintf(out + pos, out_sz - (size_t)pos, "0x08,0x%cA", imei[0]);
    for (int i = 1; i + 1 < 15 && pos + 8 < (int)out_sz; i += 2)
        pos += snprintf(out + pos, out_sz - (size_t)pos, ",0x%c%c", imei[i + 1], imei[i]);
}

/* Decode NV 550's 9-byte BCD ([0]=0x08, [1] high nibble = digit 1, [2..8] low/high). */
static int decode_imei_bcd(const uint8_t *b, int len, char *out, size_t out_sz) {
    if (!b || out_sz < 16) return 0;
    int start = (len >= 9 && b[0] == 0x08) ? 1 : 0;
    if (len - start < 8) return 0;
    int pos = 0;
    int d = (b[start] >> 4) & 0xf;
    if (d > 9) return 0;
    out[pos++] = (char)('0' + d);
    for (int i = start + 1; i <= start + 7 && pos < 15; i++) {
        int lo = b[i] & 0xf, hi = (b[i] >> 4) & 0xf;
        if (lo > 9 || hi > 9) return 0;
        out[pos++] = (char)('0' + lo);
        if (pos < 15) out[pos++] = (char)('0' + hi);
    }
    out[pos] = 0;
    return (pos == 15) ? pos : 0;
}

/* Parse "par=0x08,0x8A,..." value list into bytes. */
static int parse_par_hex_list(const char *s, uint8_t *out, int max) {
    int n = 0;
    const char *q = s;
    while (*q && n < max) {
        while (*q == ' ' || *q == '\t' || *q == ',') q++;
        if (!*q) break;
        char *endp = NULL;
        unsigned long v = strtoul(q, &endp, 0);
        if (endp == q) break;
        out[n++] = (uint8_t)v;
        q = endp;
    }
    return n;
}

static const char *ini_find_section(const char *text, const char *section) {
    size_t sl = strlen(section);
    const char *p = text;
    while ((p = strstr(p, section)) != NULL) {
        if (p == text || p[-1] == '\n') return p;
        p += sl;
    }
    return NULL;
}

/* Copy the "par=" value of [section] inside nvconfig.ini text. */
static int ini_section_par(const char *text, const char *section, char *out, size_t out_sz) {
    const char *p = ini_find_section(text, section);
    if (!p) return -1;
    const char *end = strstr(p + strlen(section), "\n[");
    size_t blen = end ? (size_t)(end - p) : strlen(p);
    char blk[512];
    if (blen >= sizeof(blk)) blen = sizeof(blk) - 1;
    memcpy(blk, p, blen);
    blk[blen] = 0;
    const char *par = strstr(blk, "par=");
    if (!par) return -1;
    par += 4;
    size_t n = strcspn(par, "\r\n");
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, par, n);
    out[n] = 0;
    return (int)n;
}

/* Replace the [section] block (or append it) in an ini text buffer. Returns new length. */
static int ini_upsert_section(char *ini, int len, const char *section, const char *block) {
    static char tmp[2048];
    const char *p = ini_find_section(ini, section);
    size_t blen = strlen(block);
    if (!p) {
        if (len + (int)blen + 2 >= (int)sizeof(tmp)) return -1;
        int t = 0;
        memcpy(tmp, ini, (size_t)len);
        t = len;
        if (t > 0 && tmp[t - 1] != '\n') tmp[t++] = '\n';
        memcpy(tmp + t, block, blen);
        t += (int)blen;
        memcpy(ini, tmp, (size_t)t);
        return t;
    }
    const char *end = strstr(p + strlen(section), "\n[");
    int head = (int)(p - ini);
    int tail_off = end ? (int)(end + 1 - ini) : len;
    int need = head + (int)blen + (len - tail_off);
    if (need < 0 || need >= (int)sizeof(tmp)) return -1;
    memcpy(tmp, ini, (size_t)head);
    memcpy(tmp + head, block, blen);
    memcpy(tmp + head + blen, ini + tail_off, (size_t)(len - tail_off));
    memcpy(ini, tmp, (size_t)need);
    return need;
}

/* Read a whole EFS file: regular-file OPEN/READ first, then special-item GET (0x0026134b). */
static int efs_read_file_any(diag_send_dci_async_req_fn pSend, int client_id,
                             const char *path, uint8_t *out, int max_len) {
    int nb = efs_read_blob(pSend, client_id, path, out, max_len);
    if (nb > 0) return nb;
    uint8_t req[256];
    int off = 0;
    put_le32(req, &off, 0x0026134bU);
    put_le32(req, &off, (uint32_t)max_len);
    put_le32(req, &off, (uint32_t)(strlen(path) + 1));
    req[off++] = 0;
    req[off++] = 0;
    memcpy(req + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    int n = dci_send_sync(pSend, client_id, req, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff < 8 || get_le32(g_dci_rsp_buf + roff + 4) != 0) return -1;
    nb = (int)get_le32(g_dci_rsp_buf + roff);
    if (nb > (n - roff - 8)) nb = n - roff - 8;
    if (nb > max_len) nb = max_len;
    if (nb > 0) memcpy(out, g_dci_rsp_buf + roff + 8, (size_t)nb);
    return nb;
}

/* Write one IMEI into nvconfig.ini. slot 1 -> [NV_SYS0] nvcode=550,
 * slot 2 -> [NV_EFS0] filepath=/nvm/context1/550; the other section is preserved. */
static int cmd_set_imei_slot(int slot, const char *imei) {
    if (slot != 2) slot = 1;
    if (!validate_imei_luhn(imei)) {
        printf("{\"ok\":false,\"error\":\"IMEI 必须为 15 位数字且通过 Luhn 校验位检查\"}\n");
        return 1;
    }

    char par[128];
    imei_format_par(imei, par, sizeof(par));

    char block[256];
    if (slot == 2)
        snprintf(block, sizeof(block),
                 "[NV_EFS0]\nset=1\ntype=2\nfilepath=%s\nlen=9\npar=%s\n",
                 IMEI2_EFS_PATH, par);
    else
        snprintf(block, sizeof(block),
                 "[NV_SYS0]\nset=1\ntype=2\nnvcode=550\nlen=9\npar=%s\n", par);

    static char ini_content[2048];
    int ini_len = 0;

    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);

    int saved_out = silence_stdout_begin();
    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        silence_stdout_end(saved_out);
        printf("{\"ok\":false,\"error\":\"dlopen libdiag.so.1 failed\"}\n");
        return 1;
    }

    Diag_LSM_Init_fn pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    Diag_LSM_DeInit_fn pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    diag_register_dci_client_fn pReg = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    diag_get_dci_support_list_fn pList = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    diag_send_dci_async_req_fn pSend = (diag_send_dci_async_req_fn)dlsym(dh, "diag_send_dci_async_req");
    diag_release_dci_client_fn pRel = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");

    if (!pInit || !pDeInit || !pReg || !pList || !pSend || !pRel || pInit(NULL) == 0) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        silence_stdout_end(saved_out);
        printf("{\"ok\":false,\"error\":\"Diag_LSM_Init failed\"}\n");
        return 1;
    }

    int client_id = 0;
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    if (pReg(&client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) != DIAG_DCI_NO_ERROR ||
        pList(reg_buf) != DIAG_DCI_NO_ERROR) {
        pDeInit();
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"DCI register failed\"}\n");
        return 1;
    }
    efs_close_leaked_fds(pSend, client_id);

    /* Read the current nvconfig.ini so the other slot's section survives the rewrite. */
    {
        static uint8_t prev[2048];
        int prev_len = efs_read_file_any(pSend, client_id, IMEI_INI_PATH, prev, (int)sizeof(prev) - 1);
        bool unreadable = (prev_len < 0);
        if (unreadable) prev_len = 0;
        prev[prev_len] = 0;
        memcpy(ini_content, prev, (size_t)prev_len);
        ini_content[prev_len] = 0;
        ini_len = ini_upsert_section(ini_content, prev_len,
                                     (slot == 2) ? "[NV_EFS0]" : "[NV_SYS0]", block);
        if (ini_len <= 0 || ini_len > 900) {
            pRel(&client_id); pDeInit();
            silence_stdout_end(saved_out);
            stop_diag_router_if_ours(started_dr, dr_pid);
            printf("{\"ok\":false,\"error\":\"nvconfig.ini merge failed\"}\n");
            return 1;
        }
        ini_content[ini_len] = 0;
        if (unreadable)
            fprintf(stderr, "WARN nvconfig.ini unreadable, other slot section not preserved\n");
    }

    /* EFS Open /nvefs/nvconfig.ini (0x0002134b, O_WRONLY|O_CREAT|O_TRUNC = 0x241, 0100666) */
    const char *efs_path = IMEI_INI_PATH;
    uint8_t req[1024];
    int off = 0;
    put_le32(req, &off, 0x0002134bU);
    put_le32(req, &off, 0x241U);
    put_le32(req, &off, 0100666U);
    memcpy(req + off, efs_path, strlen(efs_path) + 1);
    off += (int)strlen(efs_path) + 1;

    int n = dci_send_sync(pSend, client_id, req, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff < 8) {
        pRel(&client_id); pDeInit();
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"EFS open short response\"}\n");
        return 1;
    }
    int efs_fd = (int)get_le32(g_dci_rsp_buf + roff);
    int efs_err = (int)get_le32(g_dci_rsp_buf + roff + 4);
    if (efs_err != 0 || efs_fd < 0) {
        pRel(&client_id); pDeInit();
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"EFS open errno=%d\"}\n", efs_err);
        return 1;
    }

    /* EFS Write (0x0005134b) */
    off = 0;
    put_le32(req, &off, 0x0005134bU);
    put_le32(req, &off, (uint32_t)efs_fd);
    put_le32(req, &off, 0U);
    memcpy(req + off, ini_content, (size_t)ini_len);
    off += ini_len;
    n = dci_send_sync(pSend, client_id, req, off);
    roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    int written = (n - roff >= 16) ? (int)get_le32(g_dci_rsp_buf + roff + 8) : -1;
    int werr    = (n - roff >= 16) ? (int)get_le32(g_dci_rsp_buf + roff + 12) : -1;

    /* EFS Close (0x0003134b) */
    off = 0;
    put_le32(req, &off, 0x0003134bU);
    put_le32(req, &off, (uint32_t)efs_fd);
    dci_send_sync(pSend, client_id, req, off);
    if (werr == 0 && written == ini_len) {
        uint8_t sreq[32];
        int soff = 0;
        put_le32(sreq, &soff, 0x0030134bU);
        sreq[soff++] = 1; sreq[soff++] = 0;
        sreq[soff++] = '/'; sreq[soff++] = '\0';
        dci_send_sync(pSend, client_id, sreq, soff);
        usleep(600000);
    }
    pRel(&client_id);
    pDeInit();
    silence_stdout_end(saved_out);
    stop_diag_router_if_ours(started_dr, dr_pid);

    if (werr != 0 || written != ini_len) {
        printf("{\"ok\":false,\"error\":\"EFS write failed written=%d errno=%d\"}\n", written, werr);
        return 1;
    }
    if (slot == 2) {
        /* Cache the value so the status daemon can show IMEI2 without a DCI session. */
        FILE *cf = fopen(IMEI2_CACHE_PATH, "w");
        if (cf) { fprintf(cf, "%s\n", imei); fclose(cf); }
    }
    printf("{\"ok\":true,\"slot\":%d,\"imei\":\"%s\",\"par\":\"%s\",\"reboot_required\":true}\n",
           slot, imei, par);
    return 0;
}

/* -------------------- IMEI2 via stock DMS sub2 binding -------------------- */
static void *dms_make_obj(void *svc, int *maj_out, int *min_out, int *tool_out, const char **sym_out) {
    static const char sym[] = "dms_get_service_object_internal_v01";
    if (maj_out) *maj_out = -1;
    if (min_out) *min_out = -1;
    if (tool_out) *tool_out = -1;
    if (sym_out) *sym_out = NULL;

    get_svc_obj_fn fn = (get_svc_obj_fn)dlsym(svc, sym);
    if (!fn) return NULL;
    if (maj_out) *maj_out = 1;
    if (min_out) *min_out = 0x60;
    if (tool_out) *tool_out = 6;
    if (sym_out) *sym_out = sym;
    return fn(1, 0x60, 6);
}

/* Exact stock DMS Get IDs response: result/error, four string fields, then MSN.
 * The IMEI valid byte and ASCII string are at offsets 42 and 43. */
static int dms_ids_send(void *clnt, qmi_client_send_msg_sync_fn send,
                        char *imei, size_t imei_cap,
                        int *send_rc_out, uint32_t *result_out,
                        uint8_t *resp, size_t resp_cap) {
    if (imei && imei_cap) imei[0] = 0;
    if (!resp || resp_cap < 0x170 || !imei || imei_cap < 16) return -6;
    memset(resp, 0, 0x170);
    int rc = send(clnt, 0x0025, NULL, 0, resp, 0x170, 30000);
    if (send_rc_out) *send_rc_out = rc;
    uint32_t result = get_le32(resp);
    if (result_out) *result_out = result;
    if (rc != 0) return -1;
    if (result != 0) return -2;
    if (!resp[42]) return -3;

    size_t n = 0;
    while (n < 32 && resp[43 + n] >= '0' && resp[43 + n] <= '9') n++;
    if (n != 15) return -4;
    memcpy(imei, resp + 43, 15);
    imei[15] = 0;
    return validate_imei_luhn(imei) ? 0 : -5;
}

static void *dl_open_first(const char *const *names, unsigned int n) {
    for (unsigned int i = 0; i < n; i++) {
        if (!names[i] || !names[i][0]) continue;
        void *h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) return h;
    }
    return NULL;
}

static int dms_qrtr_get_imei2(char *out_imei, size_t out_cap) {
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
    struct qrtr_addr_s {
        unsigned short sq_family;
        uint32_t sq_node;
        uint32_t sq_port;
    };
    struct qrtr_ctrl_s {
        uint32_t cmd;
        uint32_t service;
        uint32_t instance;
        uint32_t node;
        uint32_t port;
    } __attribute__((packed));

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct qrtr_addr_s local;
    socklen_t sl = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &sl) < 0) {
        close(fd);
        return -1;
    }

    struct qrtr_ctrl_s lkp = { .cmd = 10 /* QRTR_TYPE_NEW_LOOKUP */, .service = 2 /* QMI_SVC_DMS */ };
    struct qrtr_addr_s ctrl = { .sq_family = AF_QIPCRTR, .sq_node = local.sq_node, .sq_port = 0xfffffffeU };
    if (sendto(fd, &lkp, sizeof(lkp), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(fd);
        return -1;
    }

    uint32_t dms_node = 0, dms_port = 0;
    bool found = false;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (poll(&pfd, 1, 500) > 0) {
        struct qrtr_ctrl_s rsp;
        struct qrtr_addr_s from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(fd, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &fl);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (rsp.cmd == 4 /* QRTR_TYPE_NEW_SERVER */) {
            if (!rsp.service && !rsp.node && !rsp.port) break;
            if (rsp.service == 2 && (!found || rsp.node == 3)) {
                dms_node = rsp.node;
                dms_port = rsp.port;
                found = true;
            }
        }
    }
    if (!found) {
        close(fd);
        return -1;
    }

    struct qrtr_addr_s dst = { .sq_family = AF_QIPCRTR, .sq_node = dms_node, .sq_port = dms_port };
    /* 1. QMI_DMS_BIND_SUBSCRIPTION (0x0054), TLV 0x01 = Secondary Subscription (2) */
    const uint8_t bind_pkt[14] = {
        0x00, 0x01, 0x00, 0x54, 0x00, 0x07, 0x00,
        0x01, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00
    };
    if (sendto(fd, bind_pkt, sizeof(bind_pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(fd);
        return -1;
    }

    uint8_t rbuf[512];
    bool bind_ok = false;
    for (int wait_i = 0; wait_i < 10; wait_i++) {
        if (poll(&pfd, 1, 200) <= 0) break;
        struct qrtr_addr_s from;
        socklen_t fl = sizeof(from);
        ssize_t rn = recvfrom(fd, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&from, &fl);
        if (rn < 7 || rbuf[0] != 0x02) continue;
        uint16_t mid = (uint16_t)(rbuf[3] | (rbuf[4] << 8));
        uint16_t mlen = (uint16_t)(rbuf[5] | (rbuf[6] << 8));
        if (mid != 0x0054 || 7 + (ssize_t)mlen > rn) continue;
        size_t off = 7;
        while (off + 3 <= (size_t)(7 + mlen)) {
            uint8_t t = rbuf[off];
            uint16_t tl = (uint16_t)(rbuf[off + 1] | (rbuf[off + 2] << 8));
            off += 3;
            if (off + tl > (size_t)(7 + mlen)) break;
            if (t == 0x02 && tl >= 4) {
                uint16_t res = (uint16_t)(rbuf[off] | (rbuf[off + 1] << 8));
                bind_ok = (res == 0);
            }
            off += tl;
        }
        break;
    }
    if (!bind_ok) {
        close(fd);
        return -1;
    }

    /* 2. QMI_DMS_GET_DEVICE_SERIAL_NUMBERS (0x0025) on the same bound socket */
    const uint8_t ids_pkt[7] = { 0x00, 0x02, 0x00, 0x25, 0x00, 0x00, 0x00 };
    if (sendto(fd, ids_pkt, sizeof(ids_pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(fd);
        return -1;
    }

    int got_sub2 = -1;
    for (int wait_i = 0; wait_i < 10; wait_i++) {
        if (poll(&pfd, 1, 200) <= 0) break;
        struct qrtr_addr_s from;
        socklen_t fl = sizeof(from);
        ssize_t rn = recvfrom(fd, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&from, &fl);
        if (rn < 7 || rbuf[0] != 0x02) continue;
        uint16_t mid = (uint16_t)(rbuf[3] | (rbuf[4] << 8));
        uint16_t mlen = (uint16_t)(rbuf[5] | (rbuf[6] << 8));
        if (mid != 0x0025 || 7 + (ssize_t)mlen > rn) continue;
        size_t off = 7;
        bool res_ok = false;
        char cand[16] = {0};
        while (off + 3 <= (size_t)(7 + mlen)) {
            uint8_t t = rbuf[off];
            uint16_t tl = (uint16_t)(rbuf[off + 1] | (rbuf[off + 2] << 8));
            off += 3;
            if (off + tl > (size_t)(7 + mlen)) break;
            if (t == 0x02 && tl >= 4) {
                uint16_t res = (uint16_t)(rbuf[off] | (rbuf[off + 1] << 8));
                res_ok = (res == 0);
            } else if (t == 0x11 && tl >= 15) {
                bool digits = true;
                for (int k = 0; k < 15; k++) {
                    if (rbuf[off + k] < '0' || rbuf[off + k] > '9') { digits = false; break; }
                }
                if (digits) {
                    memcpy(cand, rbuf + off, 15);
                    cand[15] = 0;
                }
            }
            off += tl;
        }
        if (res_ok && cand[0] && validate_imei_luhn(cand)) {
            if (out_imei && out_cap >= 16) {
                memcpy(out_imei, cand, 16);
            }
            got_sub2 = 2;
        }
        break;
    }
    close(fd);
    return got_sub2;
}

static int imei2_probe(bool verbose, char *out_imei, size_t out_cap) {
    if (!verbose && out_imei && out_cap >= 16) {
        int qrc = dms_qrtr_get_imei2(out_imei, out_cap);
        if (qrc >= 0) return qrc;
    }
    int ret = -1;
    int notifier_rc = -1, list_rc = -1, init_rc = -1;
    int event_rc = -1, bind_rc = -1, ids_rc = -1, parse_rc = -100;
    uint32_t event_result = UINT32_MAX, bind_result = UINT32_MAX, ids_result = UINT32_MAX;
    unsigned int services = 0, entries = 0;
    int maj = -1, min = -1, tool = -1;
    const char *sym = NULL;
    char error[64] = "", detail[160] = "";
    char imei[16] = "";
    void *obj = NULL, *notifier = NULL, *clnt = NULL;
    void *gcc = NULL, *stdcpp = NULL, *enc = NULL, *logh = NULL, *cci = NULL, *svc = NULL;
    qmi_client_notifier_init_fn notif_init = NULL;
    qmi_client_get_service_list_fn get_list = NULL;
    qmi_client_init_fn init_svc = NULL;
    qmi_client_send_msg_sync_fn send = NULL;
    qmi_client_release_fn release = NULL;
    qmi_cci_os_signal_type os_notif, os_cli;
    uint64_t infos_storage[64];
    qmi_service_info *infos = (qmi_service_info *)infos_storage;
    uint8_t event_req[21] = {0}, event_resp[8] = {0};
    uint8_t bind_resp[16] = {0}, ids_resp[0x170] = {0};
    uint32_t subscription = 2;

    if (out_imei && out_cap) out_imei[0] = 0;
    memset(&os_notif, 0, sizeof(os_notif));
    memset(&os_cli, 0, sizeof(os_cli));
    memset(infos_storage, 0, sizeof(infos_storage));

    /* Load the stock ABI directly, without requiring manually created symlinks. */
    static const char *gcc_names[] = {
        "/proc/1/root/lib/libgcc_s.so.1", "/lib/libgcc_s.so.1", "/usr/lib/libgcc_s.so.1"
    };
    static const char *stdcpp_names[] = {
        "/proc/1/root/usr/lib/libstdc++.so.6", "/proc/1/root/lib/libstdc++.so.6",
        "/usr/lib/libstdc++.so.6", "/lib/libstdc++.so.6"
    };
    static const char *encdec_names[] = {
        "/proc/1/root/usr/lib/libqmi_encdec.so.1", "/proc/1/root/lib/libqmi_encdec.so.1",
        "libqmi_encdec.so.1", "/usr/lib/libqmi_encdec.so.1"
    };
    static const char *log_names[] = {
        "/proc/1/root/usr/lib/liblog.so.0", "/proc/1/root/system/lib64/liblog.so",
        "/proc/1/root/vendor/lib64/liblog.so", "liblog.so.0", "/usr/lib/liblog.so.0"
    };
    static const char *cci_names[] = {
        "/proc/1/root/usr/lib/libqmi_cci.so.1", "/proc/1/root/usr/lib/libqmi_cci.so",
        "libqmi_cci.so.1", "libqmi_cci.so", "/usr/lib/libqmi_cci.so.1"
    };
    static const char *svc_names[] = {
        "/proc/1/root/usr/lib/libqmiservices.so", "/proc/1/root/usr/lib/libqmiservices.so.1",
        "libqmiservices.so", "libqmiservices.so.1", "/usr/lib/libqmiservices.so"
    };
    gcc = dl_open_first(gcc_names, sizeof(gcc_names) / sizeof(gcc_names[0]));
    stdcpp = dl_open_first(stdcpp_names, sizeof(stdcpp_names) / sizeof(stdcpp_names[0]));
    logh = dl_open_first(log_names, sizeof(log_names) / sizeof(log_names[0]));
    enc = dl_open_first(encdec_names, sizeof(encdec_names) / sizeof(encdec_names[0]));
    cci = dl_open_first(cci_names, sizeof(cci_names) / sizeof(cci_names[0]));
    svc = dl_open_first(svc_names, sizeof(svc_names) / sizeof(svc_names[0]));
    if (!cci || !svc) {
        snprintf(error, sizeof(error), "dlopen stock QMI failed");
        const char *de = dlerror();
        int k = 0;
        for (const char *p = de ? de : "unknown"; *p && k < (int)sizeof(detail) - 1; p++)
            detail[k++] = (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) ? ' ' : *p;
        detail[k] = 0;
        goto out;
    }

    notif_init = (qmi_client_notifier_init_fn)dlsym(cci, "qmi_client_notifier_init");
    get_list = (qmi_client_get_service_list_fn)dlsym(cci, "qmi_client_get_service_list");
    init_svc = (qmi_client_init_fn)dlsym(cci, "qmi_client_init");
    send = (qmi_client_send_msg_sync_fn)dlsym(cci, "qmi_client_send_msg_sync");
    release = (qmi_client_release_fn)dlsym(cci, "qmi_client_release");
    if (!notif_init || !get_list || !init_svc || !send || !release) {
        snprintf(error, sizeof(error), "missing QMI CCI symbol");
        goto out;
    }

    obj = dms_make_obj(svc, &maj, &min, &tool, &sym);
    if (!obj) {
        snprintf(error, sizeof(error), "dms service object NULL");
        goto out;
    }

    notifier_rc = notif_init(obj, &os_notif, &notifier);
    if (notifier_rc != 0 || !notifier) {
        snprintf(error, sizeof(error), "qmi_client_notifier_init failed");
        goto out;
    }

    /* Stock first queries the count, then fills service_info and uses infos[0]. */
    for (int retry = 0; retry < 15; retry++) {
        services = 0;
        list_rc = get_list(obj, NULL, NULL, &services);
        if (list_rc == 0 && services > 0) break;
        usleep(100000);
    }
    if (list_rc != 0 || services == 0) {
        snprintf(error, sizeof(error), "DMS service unavailable");
        goto out;
    }
    entries = 1;
    list_rc = get_list(obj, infos, &entries, &services);
    if (list_rc != 0 || entries == 0) {
        snprintf(error, sizeof(error), "qmi_client_get_service_list failed");
        goto out;
    }

    init_rc = init_svc(&infos[0], obj, NULL, NULL, &os_cli, &clnt);
    if (init_rc != 0 || !clnt) {
        snprintf(error, sizeof(error), "qmi_client_init failed");
        goto out;
    }

    /* zte_topsw_mdm_set_event_report: msg 0x01, 21-byte request, 8-byte response. */
    event_req[0] = event_req[1] = 1;
    event_req[5] = event_req[6] = 1;
    event_req[9] = event_req[10] = event_req[11] = event_req[12] = 1;
    event_rc = send(clnt, 0x0001, event_req, sizeof(event_req),
                    event_resp, sizeof(event_resp), 30000);
    event_result = get_le32(event_resp);

    /* zte_topsw_mdm_sub_binging: bind this same client to subscription 2. */
    bind_rc = send(clnt, 0x0054, &subscription, sizeof(subscription),
                   bind_resp, sizeof(bind_resp), 30000);
    bind_result = get_le32(bind_resp);
    if (bind_rc != 0 || bind_result != 0) {
        snprintf(error, sizeof(error), "DMS subscription 2 bind failed");
        goto out;
    }

    parse_rc = dms_ids_send(clnt, send, imei, sizeof(imei),
                            &ids_rc, &ids_result, ids_resp, sizeof(ids_resp));
    if (parse_rc != 0) {
        snprintf(error, sizeof(error), "DMS Get IDs parse failed");
        goto out;
    }

    if (out_imei && out_cap) {
        size_t n = strlen(imei);
        if (n >= out_cap) n = out_cap - 1;
        memcpy(out_imei, imei, n);
        out_imei[n] = 0;
    }
    ret = 2;

out:
    if (clnt && release) release(clnt);
    if (notifier && release) release(notifier);
    if (verbose) {
        char ids_hex[121];
        for (unsigned int i = 0; i < 60; i++)
            snprintf(ids_hex + i * 2, 3, "%02x", ids_resp[i]);
        ids_hex[120] = 0;
        printf("{\"ok\":%s,\"obj\":\"%d.%d.%d\",\"obj_sym\":\"%s\","
               "\"services\":%u,\"entries\":%u,\"notifier_rc\":%d,\"list_rc\":%d,"
               "\"init_rc\":%d,\"event_rc\":%d,\"event_result\":%u,"
               "\"bind_rc\":%d,\"bind_result\":%u,\"ids_rc\":%d,\"ids_result\":%u,"
               "\"imei_valid\":%u,\"parse_rc\":%d,\"imei\":\"%s\","
               "\"subscription\":%d,\"error\":\"%s\",\"detail\":\"%s\",\"ids_hex\":\"%s\"}\n",
               ret >= 0 ? "true" : "false", maj, min, tool, sym ? sym : "",
               services, entries, notifier_rc, list_rc, init_rc, event_rc, event_result,
               bind_rc, bind_result, ids_rc, ids_result, ids_resp[42], parse_rc, imei,
               ret >= 0 ? 2 : 0, error, detail, ids_hex);
    }
    if (svc) dlclose(svc);
    if (cci) dlclose(cci);
    (void)gcc;
    (void)stdcpp;
    (void)enc;
    (void)logh;
    return ret;
}

/* Read IMEI2 from the bound DMS sub2 client, then NV/ini/cache fallbacks. */
static int cmd_get_imei2(void) {
    char qimei[16] = {0};
    int qsub = imei2_probe(false, qimei, sizeof(qimei));
    if (qsub >= 0 && qimei[0] && validate_imei_luhn(qimei)) {
        printf("{\"ok\":true,\"imei2\":\"%s\",\"source\":\"dms_sub2\",\"subscription\":%d}\n", qimei, qsub);
        return 0;
    }

    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);
    int saved_out = silence_stdout_begin();
    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        silence_stdout_end(saved_out);
        printf("{\"ok\":false,\"error\":\"dlopen libdiag.so.1 failed\"}\n");
        return 1;
    }

    Diag_LSM_Init_fn pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    Diag_LSM_DeInit_fn pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    diag_register_dci_client_fn pReg = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    diag_get_dci_support_list_fn pList = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    diag_send_dci_async_req_fn pSend = (diag_send_dci_async_req_fn)dlsym(dh, "diag_send_dci_async_req");
    diag_release_dci_client_fn pRel = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");

    if (!pInit || !pDeInit || !pReg || !pList || !pSend || !pRel || pInit(NULL) == 0) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        silence_stdout_end(saved_out);
        printf("{\"ok\":false,\"error\":\"Diag_LSM_Init failed\"}\n");
        return 1;
    }
    int client_id = 0;
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    if (pReg(&client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) != DIAG_DCI_NO_ERROR ||
        pList(reg_buf) != DIAG_DCI_NO_ERROR) {
        pDeInit();
        stop_diag_router_if_ours(started_dr, dr_pid);
        silence_stdout_end(saved_out);
        printf("{\"ok\":false,\"error\":\"DCI register failed\"}\n");
        return 1;
    }
    efs_close_leaked_fds(pSend, client_id);

    static uint8_t buf[4096];
    char imei[16];
    char source[16] = "";
    bool ok = false;

    int nb = efs_read_file_any(pSend, client_id, IMEI2_EFS_PATH, buf, (int)sizeof(buf) - 1);
    if (nb > 0 && decode_imei_bcd(buf, nb, imei, sizeof(imei)) == 15) {
        ok = true;
        snprintf(source, sizeof(source), "%s", "nv");
    }
    if (!ok) {
        int nl = efs_read_file_any(pSend, client_id, IMEI_INI_PATH, buf, (int)sizeof(buf) - 1);
        if (nl > 0) {
            char par[128];
            buf[nl] = 0;
            if (ini_section_par((const char *)buf, "[NV_EFS0]", par, sizeof(par)) > 0) {
                uint8_t bcd[32];
                int bn = parse_par_hex_list(par, bcd, (int)sizeof(bcd));
                if (decode_imei_bcd(bcd, bn, imei, sizeof(imei)) == 15) {
                    ok = true;
                    snprintf(source, sizeof(source), "%s", "ini");
                }
            }
        }
    }

    pRel(&client_id);
    pDeInit();
    silence_stdout_end(saved_out);
    stop_diag_router_if_ours(started_dr, dr_pid);

    if (!ok) {
        /* Last resort: the value cached by the last successful set-imei2. */
        FILE *cf = fopen(IMEI2_CACHE_PATH, "r");
        if (cf) {
            if (fgets(imei, sizeof(imei), cf)) {
                size_t l = strlen(imei);
                while (l && (imei[l - 1] == '\n' || imei[l - 1] == '\r')) imei[--l] = 0;
                if (validate_imei_luhn(imei)) {
                    ok = true;
                    snprintf(source, sizeof(source), "%s", "cache");
                }
            }
            fclose(cf);
        }
    }
    if (!ok) {
        printf("{\"ok\":false,\"error\":\"未读到 IMEI2（NV 550 第二卡槽项为空）\"}\n");
        return 1;
    }
    printf("{\"ok\":true,\"imei2\":\"%s\",\"source\":\"%s\"}\n", imei, source);
    return 0;
}

/* -------------------- 6b. Voice Mode EFS NV (sms_only / ue_usage_setting) -------------------- */
static int efs_read_1b_item(diag_send_dci_async_req_fn pSend, int client_id, const char *path) {
    uint8_t req[512];
    int off = 0;
    put_le32(req, &off, 0x0002134bU);
    put_le32(req, &off, 0U);
    put_le32(req, &off, 0U);
    memcpy(req + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    int n = dci_send_sync(pSend, client_id, req, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff < 8) return -1;
    int fd = (int)get_le32(g_dci_rsp_buf + roff);
    int err = (int)get_le32(g_dci_rsp_buf + roff + 4);
    if (err != 0 || fd < 0) return -1;

    off = 0;
    put_le32(req, &off, 0x0004134bU);
    put_le32(req, &off, (uint32_t)fd);
    put_le32(req, &off, 16U);
    put_le32(req, &off, 0U);
    n = dci_send_sync(pSend, client_id, req, off);
    roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    int val = (n - roff >= 17 && get_le32(g_dci_rsp_buf + roff + 12) == 0 &&
               get_le32(g_dci_rsp_buf + roff + 8) >= 1) ? g_dci_rsp_buf[roff + 16] : -1;

    off = 0;
    put_le32(req, &off, 0x0003134bU);
    put_le32(req, &off, (uint32_t)fd);
    dci_send_sync(pSend, client_id, req, off);
    return val;
}

static bool efs_write_1b_item(diag_send_dci_async_req_fn pSend, int client_id, const char *path, uint8_t val) {
    uint8_t req[512];
    int off = 0;
    /* 1. Standard EFS2_DIAG_PUT (0x0025134b) for Special Item Files:
     *    [cmd(4), data_len=1(4), flags=O_CREAT|O_RDWR(4), seq_num=0(2), data(1), path...] */
    put_le32(req, &off, 0x0025134bU);
    put_le32(req, &off, 1U);
    put_le32(req, &off, 0x0042U);
    req[off++] = 0;
    req[off++] = 0;
    req[off++] = val;
    memcpy(req + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    dci_send_sync(pSend, client_id, req, off);
    if (efs_read_1b_item(pSend, client_id, path) == (int)val)
        return true;

    /* 2. Fallback: EFS2_DIAG_OPEN (0x241, 0100666) + WRITE (0x0005134b) + CLOSE (0x0003134b) */
    off = 0;
    put_le32(req, &off, 0x0002134bU);
    put_le32(req, &off, 0x241U);
    put_le32(req, &off, 0100666U);
    memcpy(req + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    int n = dci_send_sync(pSend, client_id, req, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff >= 8 && get_le32(g_dci_rsp_buf + roff + 4) == 0) {
        int fd = (int)get_le32(g_dci_rsp_buf + roff);
        if (fd >= 0) {
            off = 0;
            put_le32(req, &off, 0x0005134bU);
            put_le32(req, &off, (uint32_t)fd);
            put_le32(req, &off, 0U);
            req[off++] = val;
            dci_send_sync(pSend, client_id, req, off);
            off = 0;
            put_le32(req, &off, 0x0003134bU);
            put_le32(req, &off, (uint32_t)fd);
            dci_send_sync(pSend, client_id, req, off);
        }
    }
    return (efs_read_1b_item(pSend, client_id, path) == (int)val);
}

static void efs_close_leaked_fds(diag_send_dci_async_req_fn pSend, int client_id) {
    for (uint32_t lfd = 0; lfd < 16; lfd++) {
        uint8_t creq[16];
        int coff = 0;
        put_le32(creq, &coff, 0x0003134bU);
        put_le32(creq, &coff, lfd);
        dci_send_sync(pSend, client_id, creq, coff);
        coff = 0;
        put_le32(creq, &coff, 0x000d134bU); /* Also close any leaked dirp 1..15 */
        put_le32(creq, &coff, lfd);
        dci_send_sync(pSend, client_id, creq, coff);
    }
}

static int efs_read_blob(diag_send_dci_async_req_fn pSend, int client_id,
                         const char *path, uint8_t *out, int max_len);
static bool efs_write_blob(diag_send_dci_async_req_fn pSend, int client_id,
                           const char *path, const uint8_t *data, int len);

static int cmd_efs_tool(const char *op, const char *efs_path, const char *local_path) {
    if (!efs_path || !efs_path[0] || strlen(efs_path) >= 240) {
        fprintf(stderr, "ERR invalid or overlong EFS path\n");
        return 1;
    }
    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);
    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) { stop_diag_router_if_ours(started_dr, dr_pid); return 1; }

    Diag_LSM_Init_fn pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    Diag_LSM_DeInit_fn pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    diag_register_dci_client_fn pReg = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    diag_get_dci_support_list_fn pList = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    diag_send_dci_async_req_fn pSend = (diag_send_dci_async_req_fn)dlsym(dh, "diag_send_dci_async_req");
    diag_release_dci_client_fn pRel = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");

    if (!pInit || !pDeInit || !pReg || !pList || !pSend || !pRel || pInit(NULL) == 0) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        return 1;
    }
    int client_id = 0;
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    if (pReg(&client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) != DIAG_DCI_NO_ERROR ||
        pList(reg_buf) != DIAG_DCI_NO_ERROR) {
        pDeInit();
        stop_diag_router_if_ours(started_dr, dr_pid);
        return 1;
    }
    efs_close_leaked_fds(pSend, client_id);

    int rc = 0;
    if (strcmp(op, "efs-ls") == 0) {
        uint8_t req[512];
        int off = 0;
        put_le32(req, &off, 0x000b134bU); /* EFS2_DIAG_OPENDIR */
        memcpy(req + off, efs_path, strlen(efs_path) + 1);
        off += (int)strlen(efs_path) + 1;
        int n = dci_send_sync(pSend, client_id, req, off);
        int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        if (n - roff < 8 || get_le32(g_dci_rsp_buf + roff + 4) != 0) {
            printf("ERR opendir %s (err=%u)\n", efs_path, (n - roff >= 8) ? get_le32(g_dci_rsp_buf + roff + 4) : 999U);
            rc = 1;
        } else {
            uint32_t dirp = get_le32(g_dci_rsp_buf + roff);
            for (uint32_t seq = 1; seq < 512; seq++) {
                off = 0;
                put_le32(req, &off, 0x000c134bU); /* EFS2_DIAG_READDIR */
                put_le32(req, &off, dirp);
                put_le32(req, &off, seq);
                n = dci_send_sync(pSend, client_id, req, off);
                roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
                if (n - roff <= 36 || get_le32(g_dci_rsp_buf + roff + 8) != 0)
                    break;
                uint32_t etype = get_le32(g_dci_rsp_buf + roff + 12);
                uint32_t esize = get_le32(g_dci_rsp_buf + roff + 20);
                const char *ename = (const char *)(g_dci_rsp_buf + roff + 36);
                if (!ename[0]) break;
                printf("%c %8u  %s\n", (etype == 1) ? 'd' : ((etype == 2) ? 'l' : '-'), esize, ename);
            }
            off = 0;
            put_le32(req, &off, 0x000d134bU); /* EFS2_DIAG_CLOSEDIR */
            put_le32(req, &off, dirp);
            dci_send_sync(pSend, client_id, req, off);
        }
    } else if (strcmp(op, "efs-get") == 0) {
        static uint8_t blob[65536];
        int nb = efs_read_blob(pSend, client_id, efs_path, blob, sizeof(blob));
        if (nb <= 0) {
            /* Try EFS2_DIAG_GET (0x0026134b) for Special Item Files (S_IFITM) */
            uint8_t req[512];
            int off = 0;
            put_le32(req, &off, 0x0026134bU);
            put_le32(req, &off, 4096U);
            put_le32(req, &off, (uint32_t)(strlen(efs_path) + 1));
            req[off++] = 0;
            req[off++] = 0;
            memcpy(req + off, efs_path, strlen(efs_path) + 1);
            off += (int)strlen(efs_path) + 1;
            int n = dci_send_sync(pSend, client_id, req, off);
            int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
            if (n - roff >= 8 && get_le32(g_dci_rsp_buf + roff + 4) == 0) {
                nb = (int)get_le32(g_dci_rsp_buf + roff);
                if (nb > (n - roff - 8)) nb = n - roff - 8;
                if (nb > 0) memcpy(blob, g_dci_rsp_buf + roff + 8, (size_t)nb);
            }
        }
        if (nb < 0) {
            printf("ERR read %s\n", efs_path);
            rc = 1;
        } else if (local_path) {
            FILE *fp = fopen(local_path, "wb");
            if (fp) { fwrite(blob, 1, (size_t)nb, fp); fclose(fp); printf("OK %d bytes -> %s\n", nb, local_path); }
            else rc = 1;
        } else {
            printf("LEN=%d HEX=", nb);
            for (int i = 0; i < nb && i < 128; i++) printf("%02x", blob[i]);
            printf("\n");
        }
    } else if (strcmp(op, "efs-rm") == 0) {
        uint8_t ureq[512];
        int uoff = 0;
        put_le32(ureq, &uoff, 0x0008134bU); /* EFS2_DIAG_UNLINK */
        memcpy(ureq + uoff, efs_path, strlen(efs_path) + 1);
        uoff += (int)strlen(efs_path) + 1;
        int un = dci_send_sync(pSend, client_id, ureq, uoff);
        int uroff = (un >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        uint32_t uerr = (un - uroff >= 4) ? get_le32(g_dci_rsp_buf + uroff) : 999U;
        uint8_t sreq[32];
        int soff = 0;
        put_le32(sreq, &soff, 0x0030134bU);
        sreq[soff++] = 1; sreq[soff++] = 0;
        sreq[soff++] = '/'; sreq[soff++] = '\0';
        dci_send_sync(pSend, client_id, sreq, soff);
        printf("UNLINK err=%u %s\n", uerr, efs_path);
        rc = (uerr == 0 || uerr == 2 /* ENOENT */ || uerr == 0x40000002U) ? 0 : 1;
    } else if (strcmp(op, "efs-put") == 0 && local_path) {
        FILE *fp = fopen(local_path, "rb");
        if (!fp) { rc = 1; }
        else {
            static uint8_t blob[65536];
            int nb = (int)fread(blob, 1, sizeof(blob), fp);
            fclose(fp);
            if (!efs_write_blob(pSend, client_id, efs_path, blob, nb)) {
                printf("ERR write %s\n", efs_path);
                rc = 1;
            } else {
                uint8_t sreq[32];
                int soff = 0;
                put_le32(sreq, &soff, 0x0030134bU);
                sreq[soff++] = 1; sreq[soff++] = 0;
                sreq[soff++] = '/'; sreq[soff++] = '\0';
                dci_send_sync(pSend, client_id, sreq, soff);
                printf("OK wrote %d bytes -> %s\n", nb, efs_path);
            }
        }
    }

    pRel(&client_id);
    pDeInit();
    stop_diag_router_if_ours(started_dr, dr_pid);
    return rc;
}

static int efs_read_blob(diag_send_dci_async_req_fn pSend, int client_id,
                         const char *path, uint8_t *out, int max_len) {
    if (!path || strlen(path) >= 240) return -1;
    uint8_t req[512];
    int off = 0, n = -1, roff = 0;
    for (int retry = 0; retry < 3; retry++) {
        off = 0;
        put_le32(req, &off, 0x0002134bU);
        put_le32(req, &off, 0U);
        put_le32(req, &off, 0U);
        memcpy(req + off, path, strlen(path) + 1);
        off += (int)strlen(path) + 1;
        n = dci_send_sync(pSend, client_id, req, off);
        roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        if (n - roff >= 8 && get_le32(g_dci_rsp_buf + roff + 4) == 0)
            break;
        usleep(120000);
    }
    if (n - roff < 8 || get_le32(g_dci_rsp_buf + roff + 4) != 0)
        return -1;
    uint32_t fd = get_le32(g_dci_rsp_buf + roff);
    int total = 0;
    while (total < max_len) {
        int chunk = max_len - total;
        if (chunk > 256) chunk = 256;
        off = 0;
        put_le32(req, &off, 0x0004134bU);
        put_le32(req, &off, fd);
        put_le32(req, &off, (uint32_t)chunk);
        put_le32(req, &off, (uint32_t)total);
        n = dci_send_sync(pSend, client_id, req, off);
        roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        if (n - roff < 16 || get_le32(g_dci_rsp_buf + roff + 12) != 0)
            break;
        int nb = (int)get_le32(g_dci_rsp_buf + roff + 8);
        int avail = n - roff - 16;
        if (nb <= 0 || avail <= 0) break;
        if (nb > avail) nb = avail;
        if (nb > max_len - total) nb = max_len - total;
        memcpy(out + total, g_dci_rsp_buf + roff + 16, (size_t)nb);
        total += nb;
    }
    off = 0;
    put_le32(req, &off, 0x0003134bU);
    put_le32(req, &off, fd);
    dci_send_sync(pSend, client_id, req, off);
    return total;
}

static bool efs_write_blob(diag_send_dci_async_req_fn pSend, int client_id,
                           const char *path, const uint8_t *data, int len) {
    if (!path || strlen(path) >= 240) return false;
    /* 1. Try atomic EFS2_DIAG_PUT (0x0025134b) first if len <= 1536 */
    if (len > 0 && len <= 1536) {
        uint8_t preq[2048];
        int poff = 0;
        put_le32(preq, &poff, 0x0025134bU);
        put_le32(preq, &poff, (uint32_t)len);
        put_le32(preq, &poff, 0x0042U); /* O_CREAT | O_RDWR */
        preq[poff++] = 0;
        preq[poff++] = 0;
        memcpy(preq + poff, data, (size_t)len);
        poff += len;
        memcpy(preq + poff, path, strlen(path) + 1);
        poff += (int)strlen(path) + 1;
        int pn = dci_send_sync(pSend, client_id, preq, poff);
        int proff = (pn >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        if (pn - proff >= 6 && get_le32(g_dci_rsp_buf + proff + 2) == 0)
            return true;
    }

    /* 2. Standard EFS2_DIAG_OPEN + WRITE + CLOSE */
    uint8_t req[512];
    int off = 0;
    put_le32(req, &off, 0x0002134bU);
    put_le32(req, &off, 0x0242U); /* O_RDWR | O_CREAT | O_TRUNC */
    put_le32(req, &off, 0666U);
    memcpy(req + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    int n = dci_send_sync(pSend, client_id, req, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff < 8 || get_le32(g_dci_rsp_buf + roff + 4) != 0)
        return false;
    uint32_t fd = get_le32(g_dci_rsp_buf + roff);
    int pos = 0;
    bool ok = true;
    while (pos < len) {
        int chunk = len - pos;
        if (chunk > 256) chunk = 256;
        off = 0;
        put_le32(req, &off, 0x0005134bU);
        put_le32(req, &off, fd);
        put_le32(req, &off, (uint32_t)pos);
        memcpy(req + off, data + pos, (size_t)chunk);
        off += chunk;
        n = dci_send_sync(pSend, client_id, req, off);
        roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
        if (n - roff < 16 || get_le32(g_dci_rsp_buf + roff + 12) != 0) {
            ok = false;
            break;
        }
        pos += chunk;
    }
    off = 0;
    put_le32(req, &off, 0x0003134bU);
    put_le32(req, &off, fd);
    dci_send_sync(pSend, client_id, req, off);
    return ok;
}

static int silence_stdout_begin(void) {
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    int dn = open("/dev/null", O_WRONLY);
    if (dn >= 0) {
        dup2(dn, STDOUT_FILENO);
        close(dn);
    }
    return saved;
}

static void silence_stdout_end(int saved) {
    fflush(stdout);
    if (saved >= 0) {
        dup2(saved, STDOUT_FILENO);
        close(saved);
    }
}

static bool diag_nv_read_u64(diag_send_dci_async_req_fn pSend, int client_id,
                             uint16_t nv_id, uint64_t *out_val, uint16_t *out_stat) {
    /* 1. Standard DIAG_NV_READ_F (0x26, 133 bytes: [cmd:1, item:2, data:128, stat:2]) */
    uint8_t req[136];
    memset(req, 0, sizeof(req));
    req[0] = 0x26;
    req[1] = (uint8_t)(nv_id & 0xffU);
    req[2] = (uint8_t)((nv_id >> 8) & 0xffU);
    int n = dci_send_sync(pSend, client_id, req, 133);
    for (int roff = 0; roff <= 4; roff += 4) {
        if (n - roff >= 133 && g_dci_rsp_buf[roff] == 0x26) {
            uint16_t r_id = (uint16_t)(g_dci_rsp_buf[roff + 1] | ((uint16_t)g_dci_rsp_buf[roff + 2] << 8));
            uint16_t stat = (uint16_t)(g_dci_rsp_buf[roff + 131] | ((uint16_t)g_dci_rsp_buf[roff + 132] << 8));
            if (r_id == nv_id) {
                if (out_stat) *out_stat = stat;
                if (stat == 0) {
                    uint64_t v = 0;
                    memcpy(&v, g_dci_rsp_buf + roff + 3, 8);
                    if (out_val) *out_val = v;
                    return true;
                }
            }
        }
    }
    /* 2. Fallback: EFS2_DIAG_GET (0x0026134b) on /nvm/num/<nv_id> */
    char path[64];
    snprintf(path, sizeof(path), "/nvm/num/%u", (unsigned)nv_id);
    uint8_t ereq[128];
    int off = 0;
    put_le32(ereq, &off, 0x0026134bU);
    put_le32(ereq, &off, 128U);
    put_le32(ereq, &off, (uint32_t)(strlen(path) + 1));
    ereq[off++] = 0;
    ereq[off++] = 0;
    memcpy(ereq + off, path, strlen(path) + 1);
    off += (int)strlen(path) + 1;
    n = dci_send_sync(pSend, client_id, ereq, off);
    int roff = (n >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
    if (n - roff >= 8 && get_le32(g_dci_rsp_buf + roff + 4) == 0) {
        int nb = (int)get_le32(g_dci_rsp_buf + roff);
        if (nb > (n - roff - 8)) nb = n - roff - 8;
        if (nb > 0) {
            uint64_t v = 0;
            memcpy(&v, g_dci_rsp_buf + roff + 8, (nb >= 8) ? 8 : (size_t)nb);
            if (out_val) *out_val = v;
            if (out_stat) *out_stat = 0;
            return true;
        }
    }
    return false;
}

static bool diag_nv_write_u64(diag_send_dci_async_req_fn pSend, int client_id,
                              uint16_t nv_id, uint64_t val) {
    bool ok_diag = false;
    /* 1. Standard DIAG_NV_WRITE_F (0x27, 133 bytes) */
    uint8_t req[136];
    memset(req, 0, sizeof(req));
    req[0] = 0x27;
    req[1] = (uint8_t)(nv_id & 0xffU);
    req[2] = (uint8_t)((nv_id >> 8) & 0xffU);
    memcpy(req + 3, &val, 8);
    int n = dci_send_sync(pSend, client_id, req, 133);
    for (int roff = 0; roff <= 4; roff += 4) {
        if (n - roff >= 133 && g_dci_rsp_buf[roff] == 0x27) {
            uint16_t stat = (uint16_t)(g_dci_rsp_buf[roff + 131] | ((uint16_t)g_dci_rsp_buf[roff + 132] << 8));
            if (stat == 0) ok_diag = true;
        }
    }
    uint64_t chk = ~val;
    if (diag_nv_read_u64(pSend, client_id, nv_id, &chk, NULL) && chk == val)
        return true;
    return ok_diag;
}

static int cmd_nv_tool(const char *op, uint16_t nv_id, uint64_t write_val) {
    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);
    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) { stop_diag_router_if_ours(started_dr, dr_pid); return 1; }
    Diag_LSM_Init_fn pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    Diag_LSM_DeInit_fn pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    diag_register_dci_client_fn pReg = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    diag_get_dci_support_list_fn pList = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    diag_send_dci_async_req_fn pSend = (diag_send_dci_async_req_fn)dlsym(dh, "diag_send_dci_async_req");
    diag_release_dci_client_fn pRel = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");
    if (!pInit || !pDeInit || !pReg || !pList || !pSend || !pRel || pInit(NULL) == 0) {
        stop_diag_router_if_ours(started_dr, dr_pid);
        return 1;
    }
    int client_id = 0;
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    if (pReg(&client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) != DIAG_DCI_NO_ERROR ||
        pList(reg_buf) != DIAG_DCI_NO_ERROR) {
        pDeInit();
        stop_diag_router_if_ours(started_dr, dr_pid);
        return 1;
    }
    int rc = 0;
    if (strcmp(op, "nv-read") == 0) {
        uint64_t v = 0;
        uint16_t st = 0xffff;
        bool ok = diag_nv_read_u64(pSend, client_id, nv_id, &v, &st);
        printf("{\"ok\":%s,\"nv_id\":%u,\"stat\":%u,\"val\":\"0x%016llx\"}\n",
               ok ? "true" : "false", (unsigned)nv_id, (unsigned)st, (unsigned long long)v);
        rc = ok ? 0 : 1;
    } else if (strcmp(op, "nv-write") == 0) {
        bool ok = diag_nv_write_u64(pSend, client_id, nv_id, write_val);
        uint64_t v = 0;
        diag_nv_read_u64(pSend, client_id, nv_id, &v, NULL);
        uint8_t sreq[32];
        int soff = 0;
        put_le32(sreq, &soff, 0x0030134bU);
        sreq[soff++] = 1; sreq[soff++] = 0;
        sreq[soff++] = '/'; sreq[soff++] = '\0';
        dci_send_sync(pSend, client_id, sreq, soff);
        printf("{\"ok\":%s,\"nv_id\":%u,\"val\":\"0x%016llx\"}\n",
               ok ? "true" : "false", (unsigned)nv_id, (unsigned long long)v);
        rc = ok ? 0 : 1;
    }
    pRel(&client_id);
    pDeInit();
    stop_diag_router_if_ours(started_dr, dr_pid);
    return rc;
}

static void efs_build_vonr_reg_db(uint8_t out[1024]) {
    memset(out, 0, 1024);
    static const uint8_t hdr0[] = {
        0x04,0x10,0x10,0x11,0x07,0x00,0x04,0x00,0x88,0x50,0x00,0x00,0x07,0x00,0x04,0x00,
        0x67,0x26,0x11,0x04,0x00,0x00,0x00,0x88,0x50
    };
    static const uint8_t hdr88[] = {
        0x10,0x32,0x30,0x05,0x00,0x00,0x00,0x88,
        0x50,0x00,0x00,0x07,0x00,0x00,0x00,0x00,0x52,0x00,0x00,0x00,0x32,0x00,0x00,0x00,
        0x62,0x00,0x00,0x00,0x72,0x00,0x00,0x00,0x12,0x00,0x00,0x00,0x22,0x00,0x00,0x00,
        0xa2,0x00,0x00,0x00,0xb2,0x00,0x00,0x00,0xd2,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x02,0x03,0x01,0x07,0x00,0xe4,0x07,0x69,0x6d,0x73
    };
    memcpy(out, hdr0, sizeof(hdr0));
    memcpy(out + 0x88, hdr88, sizeof(hdr88));
}

static void efs_build_vonr_common_cfg(uint8_t out[1024]) {
    memset(out, 0, 1024);
    out[0] = 0x01; out[1] = 0x0e; out[2] = 0x64; out[3] = 0x80; out[4] = 0x02;
    out[0x105] = 0x01;
}

static void efs_build_vonr_rcf(uint8_t out[1024]) {
    memset(out, 0, 1024);
    out[3] = 0x1e; out[5] = 0x20; out[6] = 0x1c;
    out[0x107] = 0xc4; out[0x108] = 0x13;
}

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

struct u60_sockaddr_qrtr {
    unsigned short sq_family;
    uint32_t sq_node;
    uint32_t sq_port;
};

struct u60_qrtr_ctrl_pkt {
    uint32_t cmd;
    union {
        struct {
            uint32_t service;
            uint32_t instance;
            uint32_t node;
            uint32_t port;
        } server;
        struct {
            uint32_t node;
            uint32_t port;
        } client;
    };
} __attribute__((packed));

static int pdc_qrtr_open(uint32_t *out_node, uint32_t *out_port) {
    int sock = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) return -1;
    struct u60_sockaddr_qrtr sq;
    socklen_t sl = sizeof(sq);
    if (getsockname(sock, (struct sockaddr *)&sq, &sl) < 0) { close(sock); return -1; }
    struct u60_qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = 10; /* QRTR_TYPE_NEW_LOOKUP */
    pkt.server.service = 36; /* QMI_SVC_PDC */
    struct u60_sockaddr_qrtr ctrl = { .sq_family = AF_QIPCRTR, .sq_node = sq.sq_node, .sq_port = 0xfffffffeU };
    if (sendto(sock, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) { close(sock); return -1; }
    bool found = false;
    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    while (poll(&pfd, 1, 600) > 0) {
        struct u60_qrtr_ctrl_pkt rsp;
        struct u60_sockaddr_qrtr from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &fl);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (rsp.cmd == 4 /* QRTR_TYPE_NEW_SERVER */) {
            if (!rsp.server.service && !rsp.server.node && !rsp.server.port) break;
            if (rsp.server.service == 36 && !found) {
                *out_node = rsp.server.node;
                *out_port = rsp.server.port;
                found = true;
            }
        }
    }
    if (!found) { close(sock); return -1; }
    return sock;
}

static int pdc_qmi_wait_ind(int fd, uint32_t node, uint32_t port, uint16_t *txn,
                            uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len,
                            uint8_t *ind_out, size_t ind_cap) {
    uint8_t buf[1400], resp[2048];
    if (7 + (size_t)tlv_len > sizeof(buf)) return -1;
    uint16_t t = (*txn)++;
    buf[0] = 0x00;
    buf[1] = (uint8_t)(t & 0xff); buf[2] = (uint8_t)(t >> 8);
    buf[3] = (uint8_t)(msg_id & 0xff); buf[4] = (uint8_t)(msg_id >> 8);
    buf[5] = (uint8_t)(tlv_len & 0xff); buf[6] = (uint8_t)(tlv_len >> 8);
    if (tlv_len && tlvs) memcpy(buf + 7, tlvs, tlv_len);
    struct u60_sockaddr_qrtr dst = { .sq_family = AF_QIPCRTR, .sq_node = node, .sq_port = port };
    if (sendto(fd, buf, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) return -1;
    bool got_resp = false;
    uint64_t dl = monotonic_ms() + 2500;
    while (monotonic_ms() < dl) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, 80) <= 0) continue;
        struct u60_sockaddr_qrtr src;
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(fd, resp, sizeof(resp), 0, (struct sockaddr *)&src, &sl);
        if (n < 7 || src.sq_node != node || src.sq_port != port) continue;
        uint16_t rmsg = (uint16_t)resp[3] | ((uint16_t)resp[4] << 8);
        if (resp[0] == 0x02 && ((resp[1] | (resp[2] << 8)) == t) && rmsg == msg_id) {
            got_resp = true;
            if (n >= 14 && resp[7] == 0x02 && (resp[10] != 0 || resp[11] != 0)) return -2;
        } else if (resp[0] == 0x04 && rmsg == msg_id) {
            if (ind_out && (size_t)n <= ind_cap) memcpy(ind_out, resp, (size_t)n);
            if (n >= 12 && resp[7] == 0x01 && (resp[10] != 0 || resp[11] != 0)) return -3;
            return (int)n;
        }
    }
    return got_resp ? 0 : -1;
}

/* Auto-replace legacy CDMA 1xSRLTE hVoLTE_OPNMKT_CT with pure 3GPP VoLTE_OPNMKT_CT in MPSS PDC */
static bool pdc_ensure_ct_volte_mbn(void) {
    static const uint8_t k_ct_hvolte_id[20] = {
        0x3B,0x6A,0x9A,0x50,0xE1,0x69,0xC7,0x9D,0x37,0xB4,
        0xBA,0x04,0xAC,0x78,0x18,0x10,0xE2,0x1F,0xC0,0x44
    };
    static const uint8_t k_ct_volte_id[20] = {
        0x2D,0x2D,0x2E,0x22,0xD2,0x24,0x29,0x13,0xDA,0xE9,
        0x9C,0xD3,0x39,0xA0,0x1A,0x10,0xC4,0x37,0x5E,0x8A
    };
    static const char *const k_mbn_paths[2] = {
        "/proc/1/root/firmware/image/modem_pr/mcfg/configs/mcfg_sw/generic/China/CT/Commercial/VoLTE_OpenMkt/mcfg_sw.mbn",
        "/firmware/image/modem_pr/mcfg/configs/mcfg_sw/generic/China/CT/Commercial/VoLTE_OpenMkt/mcfg_sw.mbn"
    };
    const char *mbn_path = NULL;
    for (int i = 0; i < 2; i++) {
        if (access(k_mbn_paths[i], R_OK) == 0) { mbn_path = k_mbn_paths[i]; break; }
    }
    if (!mbn_path) return false;

    uint32_t node = 0, port = 0;
    int pdc = pdc_qrtr_open(&node, &port);
    if (pdc < 0) return false;

    uint16_t txn = 1;
    uint32_t tok = 500;
    uint8_t ind[2048];
    /* 1. List software configs (0x0024): TLV 0x10 token, TLV 0x11 config_type=1 (SW) */
    uint8_t lreq[14] = {
        0x10, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x11, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00
    };
    int ln = pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0024, lreq, sizeof(lreq), ind, sizeof(ind));
    bool has_hvolte = false, has_volte = false;
    if (ln > 16) {
        for (int i = 7; i + 20 <= ln; i++) {
            if (memcmp(ind + i, k_ct_hvolte_id, 20) == 0) has_hvolte = true;
            if (memcmp(ind + i, k_ct_volte_id, 20) == 0)  has_volte = true;
        }
    }
    if (!has_hvolte && has_volte) {
        close(pdc);
        return false;
    }

    /* Check if hVoLTE_OPNMKT_CT is currently the selected/active config on sub0 (0x0022) */
    bool hvolte_was_active = false;
    uint8_t greq[21] = {
        0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x10, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    int gn = pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0022, greq, sizeof(greq), ind, sizeof(ind));
    if (gn > 16) {
        for (int i = 7; i + 20 <= gn; i++) {
            if (memcmp(ind + i, k_ct_hvolte_id, 20) == 0) { hvolte_was_active = true; break; }
        }
    }

    FILE *fp = fopen(mbn_path, "rb");
    if (!fp) { close(pdc); return false; }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 512 * 1024) { fclose(fp); close(pdc); return false; }
    uint8_t *mbn = (uint8_t *)malloc((size_t)fsz);
    if (!mbn || fread(mbn, 1, (size_t)fsz, fp) != (size_t)fsz) { free(mbn); fclose(fp); close(pdc); return false; }
    fclose(fp);

    if (hvolte_was_active) {
        uint8_t deact[21] = {
            0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x10, 0x04, 0x00, (uint8_t)tok, 0, 0, 0,
            0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        tok++;
        pdc_qmi_wait_ind(pdc, node, port, &txn, 0x002B, deact, sizeof(deact), ind, sizeof(ind));
    }
    if (has_hvolte) {
        uint8_t del_req[38];
        int o = 0;
        del_req[o++] = 0x01; del_req[o++] = 0x04; del_req[o++] = 0x00;
        del_req[o++] = 0x01; del_req[o++] = 0x00; del_req[o++] = 0x00; del_req[o++] = 0x00;
        del_req[o++] = 0x10; del_req[o++] = 0x04; del_req[o++] = 0x00;
        memcpy(del_req + o, &tok, 4); o += 4; tok++;
        del_req[o++] = 0x11; del_req[o++] = 21; del_req[o++] = 0x00;
        del_req[o++] = 20;
        memcpy(del_req + o, k_ct_hvolte_id, 20); o += 20;
        pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0025, del_req, (uint16_t)o, ind, sizeof(ind));
    }
    if (!has_volte) {
        size_t sent = 0;
        while (sent < (size_t)fsz) {
            uint16_t chunk = (uint16_t)(((size_t)fsz - sent > 1024) ? 1024 : ((size_t)fsz - sent));
            uint8_t req[1200];
            int o = 0;
            uint16_t tlv1_len = (uint16_t)(4 + 1 + 20 + 4 + 2 + chunk);
            req[o++] = 0x01; req[o++] = (uint8_t)(tlv1_len & 0xff); req[o++] = (uint8_t)(tlv1_len >> 8);
            req[o++] = 0x01; req[o++] = 0x00; req[o++] = 0x00; req[o++] = 0x00;
            req[o++] = 20;
            memcpy(req + o, k_ct_volte_id, 20); o += 20;
            uint32_t tot = (uint32_t)fsz;
            memcpy(req + o, &tot, 4); o += 4;
            memcpy(req + o, &chunk, 2); o += 2;
            memcpy(req + o, mbn + sent, chunk); o += chunk;
            req[o++] = 0x10; req[o++] = 0x04; req[o++] = 0x00;
            memcpy(req + o, &tok, 4); o += 4; tok++;
            int rc = pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0026, req, (uint16_t)o, ind, sizeof(ind));
            if (rc < 0 && rc != -3) break;
            sent += chunk;
        }
    }
    if (hvolte_was_active) {
        uint8_t sel_req[64];
        int o = 0;
        sel_req[o++] = 0x01; sel_req[o++] = 25; sel_req[o++] = 0x00;
        sel_req[o++] = 0x01; sel_req[o++] = 0x00; sel_req[o++] = 0x00; sel_req[o++] = 0x00;
        sel_req[o++] = 20;
        memcpy(sel_req + o, k_ct_volte_id, 20); o += 20;
        sel_req[o++] = 0x10; sel_req[o++] = 0x04; sel_req[o++] = 0x00;
        memcpy(sel_req + o, &tok, 4); o += 4; tok++;
        sel_req[o++] = 0x11; sel_req[o++] = 0x04; sel_req[o++] = 0x00;
        sel_req[o++] = 0; sel_req[o++] = 0; sel_req[o++] = 0; sel_req[o++] = 0;
        pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0023, sel_req, (uint16_t)o, ind, sizeof(ind));

        uint8_t act_req[21] = {
            0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x10, 0x04, 0x00, (uint8_t)tok, (uint8_t)(tok >> 8), 0, 0,
            0x11, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        pdc_qmi_wait_ind(pdc, node, port, &txn, 0x0027, act_req, sizeof(act_req), ind, sizeof(ind));
        sleep(5); /* Wait for MCFG refresh to settle before unlocking EFS NVs */
    }
    free(mbn);
    close(pdc);
    return hvolte_was_active;
}

static int cmd_voice_nv(bool do_set, bool voice_enable) {
    bool pdc_switched = false;
    if (do_set && voice_enable)
        pdc_switched = pdc_ensure_ct_volte_mbn();

    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);
    int saved_out = silence_stdout_begin();

    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) {
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"dlopen libdiag.so.1 failed\"}\n");
        return 1;
    }

    Diag_LSM_Init_fn pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    Diag_LSM_DeInit_fn pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    diag_register_dci_client_fn pReg = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    diag_get_dci_support_list_fn pList = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    diag_send_dci_async_req_fn pSend = (diag_send_dci_async_req_fn)dlsym(dh, "diag_send_dci_async_req");
    diag_release_dci_client_fn pRel = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");

    if (!pInit || !pDeInit || !pReg || !pList || !pSend || !pRel || pInit(NULL) == 0) {
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"Diag_LSM_Init failed\"}\n");
        return 1;
    }

    int client_id = 0;
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    if (pReg(&client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) != DIAG_DCI_NO_ERROR ||
        pList(reg_buf) != DIAG_DCI_NO_ERROR) {
        pDeInit();
        silence_stdout_end(saved_out);
        stop_diag_router_if_ours(started_dr, dr_pid);
        printf("{\"ok\":false,\"error\":\"DCI register failed\"}\n");
        return 1;
    }

    /* Clean up any leaked EFS2_DIAG FDs so FS_EMFILE (0x40000009) never blocks EFS open */
    efs_close_leaked_fds(pSend, client_id);

    static const char *const k_sms_paths[2] = {
        "/nv/item_files/modem/mmode/sms_only",
        "/nv/item_files/modem/mmode/sms_only_Subscription01"
    };
    static const char *const k_usage_paths[2] = {
        "/nv/item_files/modem/mmode/ue_usage_setting",
        "/nv/item_files/modem/mmode/ue_usage_setting_Subscription01"
    };
    static const char *const k_thin_ui_paths[2] = {
        "/nv/item_files/Thin_UI/enable_thin_ui_cfg",
        "/nv/item_files/Thin_UI/enable_thin_ui_cfg_Subscription01"
    };
    static const char *const k_nr5g_voice_paths[2] = {
        "/nv/item_files/modem/mmode/nr5g_full_voice_support",
        "/nv/item_files/modem/mmode/nr5g_full_voice_support_Subscription01"
    };
    static const char *const k_thinui_setup_path = "/mmode/thinui_setup_resp_req.txt";
    static const char *const k_ims_en_sub0  = "/nv/item_files/ims/qp_ims_service_enablement_config";
    static const char *const k_ims_en_sub1  = "/nv/item_files/ims/qp_ims_service_enablement_config_Subscription01";
    static const char *const k_ims_en_bak   = "/data/openwrt-custom/state/qp_ims_service_enablement_config.bak";
    static const char *const k_ims_reg_sub0 = "/nv/item_files/ims/qp_ims_reg_config_db";
    static const char *const k_ims_reg_sub1 = "/nv/item_files/ims/qp_ims_reg_config_db_Subscription01";
    static const char *const k_ims_reg_bak  = "/data/openwrt-custom/state/qp_ims_reg_config_db.bak";
    static const char *const k_ims_com_sub0 = "/nv/item_files/ims/qp_ims_common_config";
    static const char *const k_ims_com_sub1 = "/nv/item_files/ims/qp_ims_common_config_Subscription01";
    static const char *const k_ims_rcf_sub0 = "/nv/item_files/ims/RegistrationConfiguration";
    static const char *const k_ims_rcf_sub1 = "/nv/item_files/ims/RegistrationConfiguration_Subscription01";

    int s0 = efs_read_1b_item(pSend, client_id, k_sms_paths[0]);
    int s1 = efs_read_1b_item(pSend, client_id, k_sms_paths[1]);
    int u0 = efs_read_1b_item(pSend, client_id, k_usage_paths[0]);
    int u1 = efs_read_1b_item(pSend, client_id, k_usage_paths[1]);
    int t0 = efs_read_1b_item(pSend, client_id, k_thin_ui_paths[0]);
    int t1 = efs_read_1b_item(pSend, client_id, k_thin_ui_paths[1]);
    int tsr = efs_read_1b_item(pSend, client_id, k_thinui_setup_path);
    int nfv0 = efs_read_1b_item(pSend, client_id, k_nr5g_voice_paths[0]);
    int nfv1 = efs_read_1b_item(pSend, client_id, k_nr5g_voice_paths[1]);

    /* Legacy NV 5280 = NV_DISABLE_CM_CALL_TYPE_I (bit 0 = CM_CALL_TYPE_VOICE, bit 9 = CM_CALL_TYPE_VT) */
    uint64_t nv5280 = 0x0201ULL;
    bool got_nv5280 = diag_nv_read_u64(pSend, client_id, 5280, &nv5280, NULL);

    uint8_t b0[1024] = {0}, b1[1024] = {0};
    uint8_t r0[1024] = {0}, r1[1024] = {0};
    uint8_t com0[1024] = {0};
    uint8_t rcf0[1024] = {0};
    uint8_t c0[1024] = {0}, c1[1024] = {0};
    uint8_t v0[1024] = {0}, v1[1024] = {0};
    int nb0 = efs_read_blob(pSend, client_id, k_ims_en_sub0, b0, 1024);
    int nr0 = efs_read_blob(pSend, client_id, k_ims_reg_sub0, r0, 1024);
    int ncom0 = efs_read_blob(pSend, client_id, k_ims_com_sub0, com0, 1024);
    int nrcf0 = efs_read_blob(pSend, client_id, k_ims_rcf_sub0, rcf0, 1024);
    int nc0 = efs_read_blob(pSend, client_id, "/nv/item_files/ims/IMSCodecDynamicConfig", c0, 1024);
    int nv0 = efs_read_blob(pSend, client_id, "/nv/item_files/ims/IMSVoiceDynamicConfig", v0, 1024);

    bool changed = pdc_switched;
    bool reboot_mpss = pdc_switched;
    bool ok = true;
    if (do_set) {
        mkdir("/data/openwrt-custom/state", 0755);
        mkdir("/data/openwrt-custom/state/ims_bak", 0755);
        bool prefer_data = true;
        if (access("/data/openwrt-custom/state/.voice-prefer-data-v2", F_OK) == 0) {
            FILE *vfp = fopen("/data/openwrt-custom/state/voice.json", "r");
            if (vfp) {
                char vbuf[3072] = {0};
                size_t vn = fread(vbuf, 1, sizeof(vbuf) - 1, vfp);
                vbuf[vn] = '\0';
                fclose(vfp);
                const char *pk = strstr(vbuf, "\"prefer_data\"");
                if (pk) {
                    pk += strlen("\"prefer_data\"");
                    while (*pk == ' ' || *pk == '\t' || *pk == '\r' || *pk == '\n' || *pk == ':') pk++;
                    if (strncmp(pk, "false", 5) == 0) prefer_data = false;
                }
            }
        }
        uint8_t want_sms   = voice_enable ? 0x00 : 0x01;
        uint8_t want_usage = voice_enable ? (prefer_data ? 0x01 : 0x00) : 0x01; /* 0 = VOICE_CENTRIC, 1 = DATA_CENTRIC */
        uint8_t want_thin  = voice_enable ? 0x00 : 0x01; /* 0 = Full Voice UE, 1 = Thin-UI Data Modem */
        uint8_t want_nfv   = voice_enable ? 0x01 : 0x00; /* 1 = 5G SA VoNR full voice support (omitted in CMCC OpenMkt MBN) */
        if (s0 != (int)want_sms)   { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_sms_paths[0], want_sms)) ok = false; }
        if (s1 != (int)want_sms)   { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_sms_paths[1], want_sms)) ok = false; }
        if (u0 != (int)want_usage) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_usage_paths[0], want_usage)) ok = false; }
        if (u1 != (int)want_usage) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_usage_paths[1], want_usage)) ok = false; }
        if (t0 >= 0 && t0 != (int)want_thin) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_thin_ui_paths[0], want_thin)) ok = false; }
        if (t1 >= 0 && t1 != (int)want_thin) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_thin_ui_paths[1], want_thin)) ok = false; }
        if (tsr >= 0 && tsr != (int)want_thin) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_thinui_setup_path, want_thin)) ok = false; }
        if (voice_enable) {
            if (nfv0 != 1) { changed = true; reboot_mpss = true; if (!efs_write_1b_item(pSend, client_id, k_nr5g_voice_paths[0], want_nfv)) ok = false; }
            if (nfv1 != 1) { changed = true; reboot_mpss = true; efs_write_1b_item(pSend, client_id, k_nr5g_voice_paths[1], want_nfv); }
        } else {
            if (nfv0 > 0)  { changed = true; reboot_mpss = true; efs_write_1b_item(pSend, client_id, k_nr5g_voice_paths[0], 0); }
        }

        /* Clear/restore bit 0 (CM_CALL_TYPE_VOICE) in Legacy NV 5280 (NV_DISABLE_CM_CALL_TYPE_I) */
        uint64_t base_nv5280 = got_nv5280 ? nv5280 : 0x0200ULL;
        uint64_t want_nv5280 = voice_enable ? (base_nv5280 & ~1ULL) : (base_nv5280 | 1ULL);
        if (!got_nv5280 || nv5280 != want_nv5280) {
            changed = true;
            reboot_mpss = true;
            if (!diag_nv_write_u64(pSend, client_id, 5280, want_nv5280))
                ok = false;
        }

        if (voice_enable) {
            /* Unlock Sub0 + Sub1 5G VoNR / VoLTE across all carriers (CMCC/CTCC/CUCC/CBN) */
            if (nb0 == 1024 && (b0[1] != 1 || b0[2] != 1 || b0[3] != 1 || b0[9] != 0 || b0[53] != 1)) {
                if (access(k_ims_en_bak, F_OK) != 0) {
                    FILE *fp = fopen(k_ims_en_bak, "wb");
                    if (fp) { fwrite(b0, 1, 1024, fp); fclose(fp); }
                }
                int nb1 = efs_read_blob(pSend, client_id, k_ims_en_sub1, b1, 1024);
                if (nb1 == 1024 && b1[1] == 1 && b1[2] == 1 && b1[3] == 1 && b1[9] == 0 && b1[53] == 1) {
                    memcpy(b0, b1, 1024);
                    b0[38] = 1;
                } else {
                    b0[0] = 0x08; b0[1] = 1; b0[2] = 1; b0[3] = 1; b0[9] = 0;
                    b0[34] = 1; b0[35] = 1; b0[36] = 1; b0[38] = 1;
                    b0[53] = 1; /* vonr_enabled = 1 */
                    b0[54] = 2; b0[55] = 1;
                }
                changed = true;
                reboot_mpss = true;
                if (!efs_write_blob(pSend, client_id, k_ims_en_sub0, b0, 1024)) ok = false;
                efs_write_blob(pSend, client_id, k_ims_en_sub1, b0, 1024);
            }
            /* Ensure full NR5G|LTE|IWLAN MMTEL reg_config_db (CT MBN leaves r0[2]=0x51, r0[147]=0x01 without NR5G) */
            if (nr0 != 1024 || r0[0] < 4 || r0[2] != 0x10 || r0[0x93] != 0x07) {
                if (nr0 == 1024 && access(k_ims_reg_bak, F_OK) != 0) {
                    FILE *fp = fopen(k_ims_reg_bak, "wb");
                    if (fp) { fwrite(r0, 1, 1024, fp); fclose(fp); }
                }
                int nr1 = efs_read_blob(pSend, client_id, k_ims_reg_sub1, r1, 1024);
                if (nr1 == 1024 && r1[0] >= 4 && r1[2] == 0x10 && r1[0x93] == 0x07)
                    memcpy(r0, r1, 1024);
                else
                    efs_build_vonr_reg_db(r0);
                nr0 = 1024;
                changed = true;
                reboot_mpss = true;
                if (!efs_write_blob(pSend, client_id, k_ims_reg_sub0, r0, 1024)) ok = false;
                efs_write_blob(pSend, client_id, k_ims_reg_sub1, r0, 1024);
            }
            /* Clear legacy CDMA 1xSRLTE hVoLTE flag (0x40) in qp_ims_common_config */
            if (ncom0 == 1024 && ((com0[1] & 0x40) != 0 || com0[2] != 0x64)) {
                if (access("/data/openwrt-custom/state/ims_bak/qp_ims_common_config.bak", F_OK) != 0) {
                    FILE *fp = fopen("/data/openwrt-custom/state/ims_bak/qp_ims_common_config.bak", "wb");
                    if (fp) { fwrite(com0, 1, 1024, fp); fclose(fp); }
                }
                efs_build_vonr_common_cfg(com0);
                changed = true;
                reboot_mpss = true;
                if (!efs_write_blob(pSend, client_id, k_ims_com_sub0, com0, 1024)) ok = false;
                efs_write_blob(pSend, client_id, k_ims_com_sub1, com0, 1024);
            }
            /* Clear CT legacy RegistrationConfiguration[0] = 1 */
            if (nrcf0 == 1024 && rcf0[0] != 0) {
                if (access("/data/openwrt-custom/state/ims_bak/RegistrationConfiguration.bak", F_OK) != 0) {
                    FILE *fp = fopen("/data/openwrt-custom/state/ims_bak/RegistrationConfiguration.bak", "wb");
                    if (fp) { fwrite(rcf0, 1, 1024, fp); fclose(fp); }
                }
                efs_build_vonr_rcf(rcf0);
                changed = true;
                reboot_mpss = true;
                if (!efs_write_blob(pSend, client_id, k_ims_rcf_sub0, rcf0, 1024)) ok = false;
                efs_write_blob(pSend, client_id, k_ims_rcf_sub1, rcf0, 1024);
            }
            /* Ensure Sub0 IMSCodecDynamicConfig & IMSVoiceDynamicConfig have valid audio codecs */
            if (nc0 == 1024 && c0[0] == 0xff) {
                int nc1 = efs_read_blob(pSend, client_id, "/nv/item_files/ims/IMSCodecDynamicConfig_Subscription01", c1, 1024);
                if (nc1 == 1024 && c1[0] != 0xff) {
                    if (access("/data/openwrt-custom/state/ims_bak/IMSCodecDynamicConfig.bak", F_OK) != 0) {
                        FILE *fp = fopen("/data/openwrt-custom/state/ims_bak/IMSCodecDynamicConfig.bak", "wb");
                        if (fp) { fwrite(c0, 1, 1024, fp); fclose(fp); }
                    }
                    memcpy(c0, c1, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, "/nv/item_files/ims/IMSCodecDynamicConfig", c0, 1024)) ok = false;
                }
            }
            if (nv0 == 1024 && v0[0x80] == 0 && v0[0x81] == 0 && v0[0x82] == 0 && v0[0x83] == 0) {
                int nv1 = efs_read_blob(pSend, client_id, "/nv/item_files/ims/IMSVoiceDynamicConfig_Subscription01", v1, 1024);
                if (nv1 == 1024 && (v1[0x81] != 0 || v1[0x82] != 0 || v1[0x83] != 0)) {
                    if (access("/data/openwrt-custom/state/ims_bak/IMSVoiceDynamicConfig.bak", F_OK) != 0) {
                        FILE *fp = fopen("/data/openwrt-custom/state/ims_bak/IMSVoiceDynamicConfig.bak", "wb");
                        if (fp) { fwrite(v0, 1, 1024, fp); fclose(fp); }
                    }
                    memcpy(v0, v1, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, "/nv/item_files/ims/IMSVoiceDynamicConfig", v0, 1024)) ok = false;
                }
            }
        } else {
            /* Pure data / IoT SIM mode: restore original Sub0 MiFi IMS SMS-only config */
            FILE *fp = fopen(k_ims_en_bak, "rb");
            if (fp) {
                uint8_t bak[1024];
                if (fread(bak, 1, 1024, fp) == 1024 && nb0 == 1024 && memcmp(b0, bak, 1024) != 0) {
                    memcpy(b0, bak, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, k_ims_en_sub0, b0, 1024)) ok = false;
                }
                fclose(fp);
            } else if (nb0 == 1024 && (b0[2] != 0 || b0[38] != 0)) {
                b0[2] = 0; b0[13] = 0; b0[38] = 0;
                changed = true;
                reboot_mpss = true;
                if (!efs_write_blob(pSend, client_id, k_ims_en_sub0, b0, 1024)) ok = false;
            }
            FILE *rfp = fopen(k_ims_reg_bak, "rb");
            if (rfp) {
                uint8_t rbak[1024];
                if (fread(rbak, 1, 1024, rfp) == 1024 && nr0 == 1024 && memcmp(r0, rbak, 1024) != 0) {
                    memcpy(r0, rbak, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, k_ims_reg_sub0, r0, 1024)) ok = false;
                }
                fclose(rfp);
            }
            FILE *cfp = fopen("/data/openwrt-custom/state/ims_bak/IMSCodecDynamicConfig.bak", "rb");
            if (cfp) {
                uint8_t cbak[1024];
                if (fread(cbak, 1, 1024, cfp) == 1024 && nc0 == 1024 && memcmp(c0, cbak, 1024) != 0) {
                    memcpy(c0, cbak, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, "/nv/item_files/ims/IMSCodecDynamicConfig", c0, 1024)) ok = false;
                }
                fclose(cfp);
            }
            FILE *vfp = fopen("/data/openwrt-custom/state/ims_bak/IMSVoiceDynamicConfig.bak", "rb");
            if (vfp) {
                uint8_t vbak[1024];
                if (fread(vbak, 1, 1024, vfp) == 1024 && nv0 == 1024 && memcmp(v0, vbak, 1024) != 0) {
                    memcpy(v0, vbak, 1024);
                    changed = true;
                    reboot_mpss = true;
                    if (!efs_write_blob(pSend, client_id, "/nv/item_files/ims/IMSVoiceDynamicConfig", v0, 1024)) ok = false;
                }
                fclose(vfp);
            }
        }

        if (changed) {
            /* EFS2_DIAG_SYNC_NO_WAIT (0x0030134b) + EFS2_DIAG_GET_SYNC_STATUS (0x0031134b) rmtfs flush */
            uint8_t sreq[32];
            int soff = 0;
            put_le32(sreq, &soff, 0x0030134bU);
            sreq[soff++] = 1; sreq[soff++] = 0;
            sreq[soff++] = '/'; sreq[soff++] = '\0';
            int sn = dci_send_sync(pSend, client_id, sreq, soff);
            int sroff = (sn >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
            uint32_t sync_tok = (sn - sroff >= 6) ? get_le32(g_dci_rsp_buf + sroff + 2) : 0;
            for (int poll_i = 0; poll_i < 16; poll_i++) {
                usleep(200000);
                uint8_t st_req[32];
                int st_off = 0;
                put_le32(st_req, &st_off, 0x0031134bU);
                st_req[st_off++] = 1; st_req[st_off++] = 0;
                put_le32(st_req, &st_off, sync_tok);
                st_req[st_off++] = '/'; st_req[st_off++] = '\0';
                int stn = dci_send_sync(pSend, client_id, st_req, st_off);
                int stroff = (stn >= 4 && (get_le32(g_dci_rsp_buf) & 0xffffU) == 0x134bU) ? 4 : 0;
                /* status byte at stroff + 2: 1 = FS_SYNC_COMPLETE */
                if (stn - stroff >= 7 && g_dci_rsp_buf[stroff + 2] == 1 && get_le32(g_dci_rsp_buf + stroff + 3) == 0)
                    break;
            }
            /* Extra 1.5s settle for rmtfs eMMC writeback of modemst1/modemst2 */
            usleep(1500000);
            s0  = efs_read_1b_item(pSend, client_id, k_sms_paths[0]);
            s1  = efs_read_1b_item(pSend, client_id, k_sms_paths[1]);
            u0  = efs_read_1b_item(pSend, client_id, k_usage_paths[0]);
            u1  = efs_read_1b_item(pSend, client_id, k_usage_paths[1]);
            t0  = efs_read_1b_item(pSend, client_id, k_thin_ui_paths[0]);
            t1  = efs_read_1b_item(pSend, client_id, k_thin_ui_paths[1]);
            tsr = efs_read_1b_item(pSend, client_id, k_thinui_setup_path);
            nfv0 = efs_read_1b_item(pSend, client_id, k_nr5g_voice_paths[0]);
            got_nv5280 = diag_nv_read_u64(pSend, client_id, 5280, &nv5280, NULL);
            nb0 = efs_read_blob(pSend, client_id, k_ims_en_sub0, b0, 1024);
            nr0 = efs_read_blob(pSend, client_id, k_ims_reg_sub0, r0, 1024);
            ncom0 = efs_read_blob(pSend, client_id, k_ims_com_sub0, com0, 1024);
            nrcf0 = efs_read_blob(pSend, client_id, k_ims_rcf_sub0, rcf0, 1024);
        }
    }

    pRel(&client_id);
    pDeInit();
    silence_stdout_end(saved_out);
    stop_diag_router_if_ours(started_dr, dr_pid);

    bool ims_vonr = (nfv0 == 1 && nb0 == 1024 && b0[1] == 1 && b0[2] == 1 && b0[3] == 1 && b0[9] == 0 && b0[53] == 1 &&
                     nr0 == 1024 && r0[0] >= 4 && r0[2] == 0x10 && r0[0x93] == 0x07 &&
                     (ncom0 != 1024 || (com0[1] & 0x40) == 0));
    bool cm_voice_ok = (got_nv5280 && (nv5280 & 1ULL) == 0);
    printf("{\"ok\":%s,\"voice_nv_enabled\":%s,\"ims_vonr_nv\":%s,\"cm_voice_enabled\":%s,"
           "\"nv5280\":\"0x%04llx\",\"thin_ui\":%d,\"thinui_setup_resp\":%d,"
           "\"changed\":%s,\"reboot_mpss\":%s,"
           "\"sms_only\":%d,\"sms_only_sub1\":%d,\"ue_usage\":%d,\"ue_usage_sub1\":%d}\n",
           ok ? "true" : "false",
           (s0 == 0 && (u0 == 0 || u0 == 1) && t0 == 0 && tsr <= 0 && cm_voice_ok && ims_vonr) ? "true" : "false",
           ims_vonr ? "true" : "false",
           cm_voice_ok ? "true" : "false",
           (unsigned long long)nv5280,
           t0, tsr,
           changed ? "true" : "false",
           reboot_mpss ? "true" : "false",
           s0, s1, u0, u1);
    return ok ? 0 : 1;
}

/* -------------------- 7. True Real-Time 4G/5G Neighbor Cell Streaming Engine -------------------- */

/* 196-byte HDLC-framed QSH trace subscription command (0x4B 0x44 0x9001) verified on U60 Pro SDX75 */
static const uint8_t k_qtrace_hdlc[196] = {
    0x4b,0x44,0x01,0x90,0x2e,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x00,0x00,0x00,
    0x2b,0x00,0x00,0x00,0x06,0x00,0x0f,0x00,0x09,0x00,0x7d,0x5e,0x00,0x0b,0x00,0x02,
    0x00,0x0d,0x00,0x03,0x00,0x0f,0x00,0x06,0x00,0x10,0x00,0x02,0x00,0x12,0x00,0x03,
    0x00,0x2a,0x00,0x03,0x00,0x2d,0x00,0x03,0x00,0x2f,0x00,0x07,0x00,0x34,0x00,0x0f,
    0x00,0x35,0x00,0x1f,0x00,0x36,0x00,0x07,0x00,0x3d,0x00,0x03,0x00,0x40,0x00,0x03,
    0x00,0x49,0x00,0x0b,0x00,0x4c,0x00,0x7f,0x08,0x4e,0x00,0x02,0x00,0x50,0x00,0x03,
    0x00,0x53,0x00,0x7f,0x00,0x54,0x00,0x1f,0x00,0x55,0x00,0x0f,0x00,0x56,0x00,0x03,
    0x00,0x57,0x00,0x07,0x00,0x58,0x00,0x01,0x00,0x59,0x00,0x0f,0x00,0x5e,0x00,0x01,
    0x00,0x60,0x00,0x07,0x00,0x61,0x00,0x03,0x00,0x62,0x00,0x0f,0x00,0x63,0x00,0x03,
    0x00,0x64,0x00,0x3f,0x00,0x65,0x00,0x0f,0x00,0x68,0x00,0x03,0x00,0x69,0x00,0x0f,
    0x00,0x6b,0x00,0x03,0x00,0x6c,0x00,0x03,0x00,0x6d,0x00,0x03,0x00,0x6e,0x00,0x03,
    0x00,0x6f,0x00,0x01,0x00,0x70,0x00,0x01,0x00,0x71,0x00,0x03,0x00,0x76,0x00,0x03,
    0x00,0x5c,0xbf,0x7e
};

#define MAX_LIVE_CELLS  96
#define MAX_CANDIDATES  256
#define MAX_IFREQ_OBJS  16
#define RSRP_RING_SZ    7

enum ArfcnMode {
    ARFCN_EXACT = 0,
    ARFCN_CAND_INTRA_FB = 1,
    ARFCN_CAND_SCC_FB = 2,
    ARFCN_CAND_INTER_ONLY = 3
};

typedef struct {
    bool used;
    int rat;          /* 0 = NR, 1 = LTE */
    uint32_t pci;
    uint32_t arfcn;
    uint32_t band;
    double rsrp_ring[RSRP_RING_SZ];
    uint8_t rsrp_cnt;
    uint8_t rsrp_pos;
    double rsrp;
    bool has_rsrp;
    double rsrq;
    bool has_rsrq;
    double sinr;
    bool has_sinr;
    bool is_serving;
    bool is_scc;
    bool from_ifreq;
    uint64_t last_scc_ms;
    uint32_t samples;
    uint64_t last_seen_ms;
} LiveNeighbor;

typedef struct {
    uint32_t pci;
    uint32_t arfcn;
    uint32_t band;
    uint64_t seen_ms;
} LiveCandidate;

typedef struct {
    uint32_t arfcn;
    uint32_t band;
    uint64_t seen_ms;
} LiveIfreqObj;

static pthread_mutex_t g_nbr_lock = PTHREAD_MUTEX_INITIALIZER;
static LiveNeighbor g_cells[MAX_LIVE_CELLS];
static LiveCandidate g_cands[MAX_CANDIDATES];
static LiveIfreqObj g_ifreqs[MAX_IFREQ_OBJS];
static int g_cand_head = 0;
static uint64_t g_qsh_frames = 0;
static uint64_t g_cb_bytes = 0;
static uint32_t g_cur_nr_arfcn = 0;
static uint32_t g_cur_nr_pci = 9999;
static uint64_t g_cur_nr_ms = 0;
static uint32_t g_cur_nr_scc_arfcn = 0;
static uint32_t g_cur_lte_arfcn = 0;
static uint32_t g_cur_lte_pci = 9999;
static uint64_t g_cur_lte_ms = 0;

static uint32_t infer_nr_band(uint32_t arfcn) {
    if (arfcn >= 123400 && arfcn <= 130400) return 71;
    if (arfcn >= 151600 && arfcn <= 160600) return 28;
    if (arfcn >= 160601 && arfcn <= 164200) return 20;
    if (arfcn >= 171800 && arfcn <= 173799) return 26;
    if (arfcn >= 173800 && arfcn <= 178800) return 5;
    if (arfcn >= 185000 && arfcn <= 192000) return 8;
    if (arfcn >= 361000 && arfcn <= 376000) return 3;
    if (arfcn >= 386000 && arfcn <= 398000) return 2;
    if (arfcn >= 422000 && arfcn <= 434000) return 1;
    if (arfcn >= 434001 && arfcn <= 440000) return 66;
    if (arfcn >= 460000 && arfcn <= 480000) return 40;
    if (arfcn >= 499200 && arfcn <= 537999) return 41;
    if (arfcn >= 620000 && arfcn <= 680000) return 78;
    if (arfcn >= 693334 && arfcn <= 733333) return 79;
    return 0;
}

static uint32_t infer_lte_band(uint32_t earfcn) {
    if (earfcn <= 599) return 1;
    if (earfcn >= 600 && earfcn <= 1199) return 2;
    if (earfcn >= 1200 && earfcn <= 1949) return 3;
    if (earfcn >= 1950 && earfcn <= 2399) return 4;
    if (earfcn >= 2400 && earfcn <= 2649) return 5;
    if (earfcn >= 2750 && earfcn <= 3449) return 7;
    if (earfcn >= 3450 && earfcn <= 3799) return 8;
    if (earfcn >= 5850 && earfcn <= 5999) return 18;
    if (earfcn >= 6000 && earfcn <= 6149) return 19;
    if (earfcn >= 6150 && earfcn <= 6449) return 20;
    if (earfcn >= 8690 && earfcn <= 9039) return 26;
    if (earfcn >= 9210 && earfcn <= 9659) return 28;
    if (earfcn >= 36200 && earfcn <= 36349) return 34;
    if (earfcn >= 37750 && earfcn <= 38249) return 38;
    if (earfcn >= 38250 && earfcn <= 38649) return 39;
    if (earfcn >= 38650 && earfcn <= 39649) return 40;
    if (earfcn >= 39650 && earfcn <= 41589) return 41;
    if (earfcn >= 41590 && earfcn <= 43589) return 42;
    return 0;
}

static double median_rsrp(const double *ring, int cnt) {
    double tmp[RSRP_RING_SZ];
    if (cnt <= 0) return -120.0;
    if (cnt > RSRP_RING_SZ) cnt = RSRP_RING_SZ;
    for (int i = 0; i < cnt; i++) tmp[i] = ring[i];
    for (int i = 0; i < cnt; i++) {
        for (int j = i + 1; j < cnt; j++) {
            if (tmp[j] < tmp[i]) {
                double t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t;
            }
        }
    }
    if (cnt & 1) return tmp[cnt / 2];
    return (tmp[cnt / 2 - 1] + tmp[cnt / 2]) * 0.5;
}

static void record_ifreq_obj_locked(uint32_t arfcn, uint32_t band, uint64_t now_ms) {
    if (arfcn < 100000 || arfcn > 3279165) return;
    if (band == 0 || band > 512) band = infer_nr_band(arfcn);
    int slot = -1, oldest = 0;
    for (int i = 0; i < MAX_IFREQ_OBJS; i++) {
        if (g_ifreqs[i].arfcn == arfcn) { slot = i; break; }
        if (g_ifreqs[i].arfcn == 0 && slot < 0) slot = i;
        if (g_ifreqs[i].seen_ms < g_ifreqs[oldest].seen_ms) oldest = i;
    }
    if (slot < 0) slot = oldest;
    g_ifreqs[slot].arfcn = arfcn;
    if (band > 0) g_ifreqs[slot].band = band;
    g_ifreqs[slot].seen_ms = now_ms;
}

static uint32_t single_active_ifreq_locked(uint64_t now_ms, uint32_t *out_band) {
    uint32_t found_arfcn = 0, found_band = 0;
    int cnt = 0;
    for (int i = 0; i < MAX_IFREQ_OBJS; i++) {
        if (g_ifreqs[i].arfcn >= 100000 &&
            g_ifreqs[i].arfcn != g_cur_nr_arfcn &&
            (now_ms >= g_ifreqs[i].seen_ms && now_ms - g_ifreqs[i].seen_ms <= 25000ULL)) {
            found_arfcn = g_ifreqs[i].arfcn;
            found_band = g_ifreqs[i].band;
            cnt++;
        }
    }
    if (cnt == 1) {
        if (out_band && *out_band == 0) *out_band = found_band;
        return found_arfcn;
    }
    return 0;
}

/* Deduplicated candidate table + in-place upgrade of any staged arfcn==0 cell */
static void push_candidate_locked(uint32_t pci, uint32_t arfcn, uint32_t band, uint64_t now_ms) {
    if (pci > 1007 || arfcn == 0 || arfcn > 3279165) return;
    int rat = (arfcn >= 100000 || pci > 503) ? 0 : 1;
    if (band == 0 || band > 512)
        band = (rat == 0) ? infer_nr_band(arfcn) : infer_lte_band(arfcn);

    bool updated = false;
    for (int i = 0; i < MAX_CANDIDATES; i++) {
        if (g_cands[i].pci == pci && g_cands[i].arfcn == arfcn) {
            if (band > 0) g_cands[i].band = band;
            g_cands[i].seen_ms = now_ms;
            updated = true;
            break;
        }
    }
    if (!updated) {
        g_cands[g_cand_head] = (LiveCandidate){
            .pci = pci, .arfcn = arfcn, .band = band, .seen_ms = now_ms
        };
        g_cand_head = (g_cand_head + 1) % MAX_CANDIDATES;
    }

    /* If we staged an RSRP measurement for this PCI with arfcn==0, upgrade it in-place */
    bool exact_exists = false;
    for (int i = 0; i < MAX_LIVE_CELLS; i++) {
        if (g_cells[i].used && g_cells[i].rat == rat &&
            g_cells[i].pci == pci && g_cells[i].arfcn == arfcn) {
            if (band > 0 && g_cells[i].band == 0) g_cells[i].band = band;
            exact_exists = true;
            break;
        }
    }
    if (!exact_exists) {
        for (int i = 0; i < MAX_LIVE_CELLS; i++) {
            LiveNeighbor *c = &g_cells[i];
            if (c->used && c->rat == rat && c->pci == pci && c->arfcn == 0) {
                if (c->from_ifreq && rat == 0 && g_cur_nr_arfcn > 0 && arfcn == g_cur_nr_arfcn)
                    continue;
                c->arfcn = arfcn;
                if (band > 0) c->band = band;
                break;
            }
        }
    }
}

static uint32_t lookup_candidate_arfcn_locked(uint32_t pci, bool prefer_inter,
                                              uint64_t now_ms, uint32_t *io_band)
{
    uint32_t best_arfcn = 0, best_band = 0;
    uint64_t best_ms = 0;
    for (int pass = (prefer_inter ? 0 : 1); pass < 2; pass++) {
        for (int i = 0; i < MAX_CANDIDATES; i++) {
            const LiveCandidate *cd = &g_cands[i];
            if (cd->pci != pci || cd->arfcn < 100000) continue;
            if (now_ms < cd->seen_ms || (now_ms - cd->seen_ms) > 30000ULL) continue;
            if (pass == 0 && g_cur_nr_arfcn > 0 && cd->arfcn == g_cur_nr_arfcn) continue;
            if (cd->seen_ms >= best_ms) {
                best_ms = cd->seen_ms;
                best_arfcn = cd->arfcn;
                best_band = cd->band;
            }
        }
        if (best_arfcn > 0) break;
    }
    if (best_arfcn > 0 && io_band && *io_band == 0)
        *io_band = best_band;
    return best_arfcn;
}

static void mark_serving_exclusive_locked(int rat, uint32_t pci, uint32_t arfcn, uint64_t now_ms) {
    if (rat == 0) {
        if (arfcn > 0) g_cur_nr_arfcn = arfcn;
        if (pci <= 1007) g_cur_nr_pci = pci;
        g_cur_nr_ms = now_ms;
    } else if (rat == 1) {
        if (arfcn > 0) g_cur_lte_arfcn = arfcn;
        if (pci <= 503) g_cur_lte_pci = pci;
        g_cur_lte_ms = now_ms;
    }
    for (int i = 0; i < MAX_LIVE_CELLS; i++) {
        if (!g_cells[i].used || g_cells[i].rat != rat) continue;
        if (g_cells[i].pci != pci || (arfcn > 0 && g_cells[i].arfcn > 0 && g_cells[i].arfcn != arfcn))
            g_cells[i].is_serving = false;
    }
}

static void upsert_cell_locked(int rat, uint32_t pci, uint32_t arfcn, uint32_t band,
                               enum ArfcnMode amode, bool from_ifreq,
                               bool has_rsrp, double rsrp,
                               bool has_rsrq, double rsrq,
                               bool has_sinr, double sinr,
                               bool is_serving, bool is_scc, uint64_t now_ms)
{
    if (pci > 1007) return;
    if (band > 512) band = 0;

    if (rat == 0 && arfcn == 0 && amode != ARFCN_EXACT) {
        if (amode == ARFCN_CAND_INTER_ONLY) {
            arfcn = lookup_candidate_arfcn_locked(pci, true, now_ms, &band);
            if (arfcn == 0)
                arfcn = single_active_ifreq_locked(now_ms, &band);
            /* NEVER fallback to g_cur_nr_arfcn for Event A4/A5 inter-frequency cells! */
        } else if (amode == ARFCN_CAND_SCC_FB) {
            arfcn = lookup_candidate_arfcn_locked(pci, true, now_ms, &band);
            if (arfcn == 0 && g_cur_nr_scc_arfcn > 0)
                arfcn = g_cur_nr_scc_arfcn;
        } else if (amode == ARFCN_CAND_INTRA_FB) {
            if (pci == g_cur_nr_pci && g_cur_nr_arfcn > 0) {
                arfcn = g_cur_nr_arfcn;
            } else {
                arfcn = lookup_candidate_arfcn_locked(pci, false, now_ms, &band);
                if (arfcn == 0 && g_cur_nr_arfcn > 0)
                    arfcn = g_cur_nr_arfcn;
            }
        }
    }

    if (band == 0 && arfcn > 0)
        band = (rat == 0) ? infer_nr_band(arfcn) : infer_lte_band(arfcn);

    if (is_serving)
        mark_serving_exclusive_locked(rat, pci, arfcn, now_ms);

    int slot = -1, free_slot = -1, oldest = 0;
    if (arfcn > 0) {
        /* Priority 1: Exact (rat, pci, arfcn) match */
        for (int i = 0; i < MAX_LIVE_CELLS; i++) {
            if (!g_cells[i].used) {
                if (free_slot < 0) free_slot = i;
                continue;
            }
            if (g_cells[i].rat == rat && g_cells[i].pci == pci && g_cells[i].arfcn == arfcn) {
                slot = i;
                break;
            }
            if (g_cells[i].last_seen_ms < g_cells[oldest].last_seen_ms)
                oldest = i;
        }
        /* Priority 2: Upgrade unresolved (rat, pci, arfcn==0) staging slot */
        if (slot < 0) {
            for (int i = 0; i < MAX_LIVE_CELLS; i++) {
                if (g_cells[i].used && g_cells[i].rat == rat &&
                    g_cells[i].pci == pci && g_cells[i].arfcn == 0) {
                    if (g_cells[i].from_ifreq && rat == 0 && g_cur_nr_arfcn > 0 && arfcn == g_cur_nr_arfcn)
                        continue;
                    slot = i;
                    break;
                }
            }
        }
    } else {
        /* Unresolved arfcn == 0: keep in dedicated staging slot for (rat, pci, 0) */
        for (int i = 0; i < MAX_LIVE_CELLS; i++) {
            if (!g_cells[i].used) {
                if (free_slot < 0) free_slot = i;
                continue;
            }
            if (g_cells[i].rat == rat && g_cells[i].pci == pci && g_cells[i].arfcn == 0) {
                slot = i;
                break;
            }
            if (g_cells[i].last_seen_ms < g_cells[oldest].last_seen_ms)
                oldest = i;
        }
    }

    if (slot < 0) {
        if (free_slot >= 0) {
            slot = free_slot;
        } else {
            slot = oldest;
            memset(&g_cells[slot], 0, sizeof(LiveNeighbor));
        }
    }

    LiveNeighbor *c = &g_cells[slot];
    if (!c->used) {
        memset(c, 0, sizeof(LiveNeighbor));
        c->used = true;
        c->rat = rat;
        c->pci = pci;
    }
    if (arfcn > 0) c->arfcn = arfcn;
    if (band > 0)  c->band = band;
    if (from_ifreq) c->from_ifreq = true;

    /* Ignore <= -120 dBm noise-floor / dead-signal readings for neighbor cells */
    double min_valid_rsrp = is_serving ? -140.0 : -119.5;
    if (has_rsrp && rsrp > min_valid_rsrp && rsrp <= -25.0) {
        c->rsrp_ring[c->rsrp_pos] = rsrp;
        c->rsrp_pos = (uint8_t)((c->rsrp_pos + 1) % RSRP_RING_SZ);
        if (c->rsrp_cnt < RSRP_RING_SZ) c->rsrp_cnt++;
        c->rsrp = median_rsrp(c->rsrp_ring, c->rsrp_cnt);
        c->has_rsrp = true;
    }
    if (has_rsrq && rsrq >= -35.0 && rsrq <= 0.0) {
        c->rsrq = c->has_rsrq ? (c->rsrq * 0.4 + rsrq * 0.6) : rsrq;
        c->has_rsrq = true;
    }
    if (has_sinr && sinr >= -25.0 && sinr <= 50.0) {
        c->sinr = sinr;
        c->has_sinr = true;
    }
    if (is_serving) {
        c->is_serving = true;
        c->from_ifreq = false;
    } else if (rat == 0 && c->arfcn > 0 && c->arfcn == g_cur_nr_arfcn && pci == g_cur_nr_pci &&
               (now_ms - g_cur_nr_ms <= 10000ULL)) {
        c->is_serving = true;
    }
    if (is_scc) {
        c->is_scc = true;
        c->last_scc_ms = now_ms;
    }
    c->samples++;
    c->last_seen_ms = now_ms;
}

static bool decode_lte_rsrp_val(int32_t raw, double *out) {
    if (raw >= -140 && raw <= -30) { *out = (double)raw; return true; }
    if (raw >= -1400 && raw <= -300) { *out = (double)raw / 10.0; return true; }
    return false;
}

static bool decode_lte_rsrq_val(int32_t raw, double *out) {
    if (raw >= -30 && raw <= -3) { *out = (double)raw; return true; }
    if (raw >= -300 && raw <= -20) { *out = (double)raw / 10.0; return true; }
    return false;
}

static void parse_qsh_9d_frame(const uint8_t *p, int len) {
    if (len < 16 || p[0] != 0x9d) return;
    int word_count = (int)p[4] - 0x13;
    if (word_count <= 0 || word_count > 236 || len < (word_count + 4) * 4)
        return;

    uint32_t log_id = get_le32(p + 12);
    uint32_t w[240];
    for (int i = 0; i < word_count; i++)
        w[i] = get_le32(p + 16 + i * 4);

    uint64_t now_ms = monotonic_ms();
    pthread_mutex_lock(&g_nbr_lock);
    g_qsh_frames++;

    /* 0. RRC MeasObjectNR / Frequency Table (0xf94016c8):
     *    w[0]=idx, w[1]=NR-ARFCN, w[2]=Band, w[3]=type (0=SpCell, 1=SCell, 16=Inter-Freq MeasObjectNR) */
    if (log_id == 0xf94016c8U && word_count >= 4 && w[1] >= 100000 && w[1] <= 3279165) {
        if (w[3] == 0) {
            g_cur_nr_arfcn = w[1];
        } else if (w[3] == 1) {
            g_cur_nr_scc_arfcn = w[1];
        } else if (w[3] == 16) {
            record_ifreq_obj_locked(w[1], w[2], now_ms);
        }
    }

    /* 1. Master NR Multi-Frequency Per-Cell RRM Table (0xda0512c4) & Direct SCell/Multi-Carrier Hashes:
     *    Self-contained atomic (PCI + NR-ARFCN + RSRP) in a single QSH frame! */
    if (log_id == 0xda0512c4U && word_count >= 6) {
        uint32_t pci = w[1], arfcn = w[2];
        double rsrp = (double)((int32_t)w[4]) / 128.0;
        if (pci <= 1007 && arfcn >= 100000 && arfcn <= 3279165 && rsrp >= -145.0 && rsrp <= -25.0) {
            push_candidate_locked(pci, arfcn, 0, now_ms);
            upsert_cell_locked(0, pci, arfcn, 0, ARFCN_EXACT,
                               (g_cur_nr_arfcn > 0 && arfcn != g_cur_nr_arfcn),
                               true, rsrp, false, 0, false, 0, false, false, now_ms);
        }
    } else {
        uint32_t d_pci = 9999, d_arfcn = 0, d_band = 0;
        double d_rsrp = -999.0;
        bool got_direct_nr = false;
        switch (log_id) {
            case 0xbc75f6f4U:
                if (word_count >= 6) { d_arfcn = w[1]; d_pci = w[2]; d_band = w[3]; d_rsrp = (double)((int32_t)w[5]); got_direct_nr = true; }
                break;
            case 0xd90442d8U:
                if (word_count >= 5) { d_pci = w[0]; d_arfcn = w[1]; d_band = w[3]; d_rsrp = (double)((int32_t)w[4]); got_direct_nr = true; }
                break;
            case 0xbcbb21f8U:
                if (word_count >= 5) { d_arfcn = w[1]; d_pci = w[2]; d_rsrp = (double)((int32_t)w[4]); got_direct_nr = true; }
                break;
            case 0xbcbb25fcU:
                if (word_count >= 3) { d_arfcn = w[0]; d_pci = w[1]; d_rsrp = (double)((int32_t)w[2]); got_direct_nr = true; }
                break;
            case 0xf9fb65e5U:
                if (word_count >= 7) { d_band = w[1] + 1; d_pci = w[2]; d_arfcn = w[4]; d_rsrp = (double)((int32_t)w[6]); got_direct_nr = true; }
                break;
            default: break;
        }
        if (got_direct_nr && d_pci <= 1007 && d_arfcn >= 100000 && d_arfcn <= 3279165 &&
            d_rsrp >= -145.0 && d_rsrp <= -25.0) {
            if (d_band > 512) d_band = 0;
            push_candidate_locked(d_pci, d_arfcn, d_band, now_ms);
            upsert_cell_locked(0, d_pci, d_arfcn, d_band, ARFCN_EXACT,
                               (g_cur_nr_arfcn > 0 && d_arfcn != g_cur_nr_arfcn),
                               true, d_rsrp, false, 0, false, 0, false, false, now_ms);
        }
    }

    /* 2. Candidate cell identity records (NR & LTE intra + inter-frequency) */
    uint32_t c_band = 0, c_arfcn = 0, c_pci = 9999;
    bool got_cand = false;
    switch (log_id) {
        case 0xd8fc0f04U: case 0xd8facf74U: case 0xd8f773e8U: case 0xd8fc5cc0U:
        case 0xd8fb8ad0U: case 0xd8f82d98U: case 0xd8f84514U:
            if (word_count >= 4) { c_band = w[0]; c_arfcn = w[1]; c_pci = w[2]; got_cand = true; }
            break;
        case 0xd8f90170U: case 0xd8f918ecU:
            if (word_count >= 3) { c_band = w[0]; c_arfcn = w[1]; c_pci = w[2]; got_cand = true; }
            break;
        case 0xda014184U:
            if (word_count >= 6) { c_pci = w[2]; c_arfcn = w[4]; got_cand = true; }
            break;
        case 0xd9fbe1e0U:
            if (word_count >= 6) { c_pci = w[2]; c_arfcn = w[4]; c_band = w[5] + 1; got_cand = true; }
            break;
        case 0xd8f8b76cU:
            if (word_count >= 3) { c_pci = w[0]; c_arfcn = w[1]; c_band = w[2] + 1; got_cand = true; }
            break;
        case 0xda3d5700U:
            if (word_count >= 3) { c_arfcn = w[0]; c_band = w[1]; c_pci = w[2]; got_cand = true; }
            break;
        case 0xda12f898U:
            if (word_count >= 4) { c_pci = w[1]; c_band = w[2]; c_arfcn = w[3]; got_cand = true; }
            break;
        case 0xd9fca428U: case 0xf93fc16aU:
            if (word_count >= 7) { c_pci = w[2]; c_arfcn = w[4]; got_cand = true; }
            break;
        case 0xd9fc7a44U: case 0xf93fc624U:
            if (word_count >= 6) { c_pci = w[1]; c_arfcn = w[3]; got_cand = true; }
            break;
        case 0xf9ad1341U:
            if (word_count >= 5) { c_arfcn = w[0]; c_pci = w[1]; got_cand = true; }
            break;
        case 0xbcbafaecU:
            if (word_count >= 3) { c_arfcn = w[0]; c_pci = w[1]; got_cand = true; }
            break;
        case 0xf9ad3b01U: case 0xd9fcb7d8U: case 0xda3cb354U:
            if (word_count >= 2) { c_arfcn = w[0]; c_pci = w[1]; got_cand = true; }
            break;
        case 0xd8f72994U: case 0xd9877e9cU:
            if (word_count >= 5) { c_pci = w[0]; c_arfcn = w[1]; got_cand = true; }
            break;
        case 0xd8f7e394U:
            if (word_count >= 4) { c_pci = w[0]; c_arfcn = w[1]; got_cand = true; }
            break;
        default: break;
    }
    if (got_cand && c_pci <= 1007 && c_arfcn > 0 && c_arfcn <= 3279165 && c_band <= 1024) {
        push_candidate_locked(c_pci, c_arfcn, c_band, now_ms);
    }

    /* 3. Current NR ARFCN & Serving Cell records */
    if (log_id == 0xdcdda754U && word_count >= 5 && w[4] > 0) {
        g_cur_nr_arfcn = w[4];
    } else if (log_id == 0xd9b9c660U && word_count >= 2 && w[0] > 100000) {
        g_cur_nr_arfcn = w[0];
    } else if (log_id == 0xdcdda85cU && word_count >= 5 && w[1] <= 1007 && g_cur_nr_arfcn > 0) {
        upsert_cell_locked(0, w[1], g_cur_nr_arfcn, 0, ARFCN_EXACT, false,
                           true, (double)((int32_t)w[2]) / 10.0,
                           true, (double)((int32_t)w[3]) / 10.0,
                           true, (double)((int32_t)w[4]) / 10.0,
                           true, false, now_ms);
    }

    /* 4. 5G NR Inter-Frequency Measurement Reports (3GPP Event A4: 0xda053fa0, Event A5: 0xda0545b8) */
    if ((log_id == 0xda053fa0U && word_count >= 5) ||
        (log_id == 0xda0545b8U && word_count >= 7)) {
        if (w[3] <= 1007) {
            double rsrp = (double)((int32_t)w[4]) / 128.0;
            if (rsrp >= -145.0 && rsrp <= -25.0) {
                upsert_cell_locked(0, w[3], 0, 0, ARFCN_CAND_INTER_ONLY, true,
                                   true, rsrp, false, 0, false, 0, false, false, now_ms);
            }
        }
    }

    /* 5. 5G NR Intra-Frequency (Event A3) & SCell (Event A6: 0xda054a0c) Measurement Reports */
    switch (log_id) {
        case 0xda054a0cU:
            if (word_count >= 11 && w[3] <= 1007 && w[5] <= 1007) {
                double rsrp1 = (double)((int32_t)w[4]) / 128.0;
                double rsrp2 = (double)((int32_t)w[6]) / 128.0;
                if (rsrp1 >= -145.0 && rsrp1 <= -25.0)
                    upsert_cell_locked(0, w[3], 0, 0, ARFCN_CAND_SCC_FB, false,
                                       true, rsrp1, false, 0, false, 0, false, false, now_ms);
                if (w[5] != w[3] && rsrp2 >= -145.0 && rsrp2 <= -25.0)
                    upsert_cell_locked(0, w[5], 0, 0, ARFCN_CAND_SCC_FB, false,
                                       true, rsrp2, false, 0, false, 0, false, false, now_ms);
            }
            break;
        case 0xda01a364U: case 0xda016098U: case 0xf9486c3cU:
        case 0xda0539fcU: case 0xda01af24U:
        case 0xda019f14U: case 0xda06ba1cU: case 0xda06aa0cU:
            if (word_count >= 11 && w[3] <= 1007 && w[5] <= 1007) {
                double rsrp1 = (double)((int32_t)w[4]) / 128.0;
                double rsrp2 = (double)((int32_t)w[6]) / 128.0;
                if (rsrp1 >= -145.0 && rsrp1 <= -25.0)
                    upsert_cell_locked(0, w[3], 0, 0, ARFCN_CAND_INTRA_FB, false,
                                       true, rsrp1, false, 0, false, 0, false, false, now_ms);
                if (w[5] != w[3] && rsrp2 >= -145.0 && rsrp2 <= -25.0)
                    upsert_cell_locked(0, w[5], 0, 0, ARFCN_CAND_INTRA_FB, false,
                                       true, rsrp2, false, 0, false, 0, false, false, now_ms);
            }
            break;
        default: break;
    }

    /* 6. 4G LTE Intra/Inter-Freq & IRAT B1/B2 Neighbor Measurement Reports (with RSRP & RSRQ) */
    uint32_t l_arfcn = 0, l_pci = 9999;
    double l_rsrp = 0, l_rsrq = 0;
    bool has_lrp = false, has_lrq = false, l_ok = false;
    switch (log_id) {
        case 0xd936846cU:
        case 0xd939607cU:
            if (word_count >= 2) { l_arfcn = w[0]; l_pci = w[1]; l_ok = true; }
            break;
        case 0xd8fe54a0U:
            if (word_count >= 4) {
                l_arfcn = w[0]; l_pci = w[1]; l_ok = true;
                has_lrp = decode_lte_rsrp_val((int32_t)w[2], &l_rsrp);
                has_lrq = decode_lte_rsrq_val((int32_t)w[3], &l_rsrq);
            }
            break;
        case 0xd8fea29cU:
            if (word_count >= 6) {
                l_arfcn = w[1]; l_pci = w[2]; l_ok = true;
                has_lrp = decode_lte_rsrp_val((int32_t)w[3], &l_rsrp);
                has_lrq = decode_lte_rsrq_val((int32_t)w[4], &l_rsrq);
            }
            break;
        case 0xd8f02d94U: case 0xd8fea210U:
            if (word_count >= 6 && w[1] != 0) {
                l_arfcn = w[2]; l_pci = w[3]; l_ok = true;
                has_lrp = decode_lte_rsrp_val((int32_t)w[4], &l_rsrp);
                has_lrq = decode_lte_rsrq_val((int32_t)w[5], &l_rsrq);
            }
            break;
        case 0xd93960a0U: case 0xd8fea258U:
            if (word_count >= 5) {
                l_arfcn = w[0]; l_pci = w[1]; l_ok = true;
                has_lrp = decode_lte_rsrp_val((int32_t)w[2], &l_rsrp);
                has_lrq = decode_lte_rsrq_val((int32_t)w[3], &l_rsrq);
            }
            break;
        case 0xd94f5690U:
            if (word_count >= 6) {
                l_arfcn = w[0]; l_pci = w[1]; l_ok = true;
                int32_t iv = (int32_t)w[2];
                if (iv >= -140 && iv <= -30 && w[3] <= 9999) {
                    l_rsrp = (double)iv - (double)w[3] / 10000.0;
                    has_lrp = true;
                }
            }
            break;
        default: break;
    }
    if (l_ok && l_arfcn > 0 && l_arfcn <= 262143 && l_pci <= 503) {
        push_candidate_locked(l_pci, l_arfcn, 0, now_ms);
        if (has_lrp) {
            upsert_cell_locked(1, l_pci, l_arfcn, 0, ARFCN_EXACT,
                               (g_cur_lte_arfcn > 0 && l_arfcn != g_cur_lte_arfcn),
                               has_lrp, l_rsrp, has_lrq, l_rsrq, false, 0, false, false, now_ms);
        }
    }

    pthread_mutex_unlock(&g_nbr_lock);
}

/* Stream state for HDLC unescaping inside DIAG callback */
static uint8_t g_hdlc_frame[2048];
static int g_hdlc_len = 0;
static bool g_hdlc_esc = false;

static int on_diag_stream_cb(unsigned char *buf, int len, void *ctx) {
    (void)ctx;
    if (!buf || len <= 0) return 0;

    pthread_mutex_lock(&g_nbr_lock);
    g_cb_bytes += (uint64_t)len;
    pthread_mutex_unlock(&g_nbr_lock);

    /* Pass 1: Check for HDLC 0x7E-delimited frames */
    bool saw_7e = false;
    for (int i = 0; i < len; i++) {
        if (buf[i] == 0x7e) { saw_7e = true; break; }
    }
    if (saw_7e) {
        for (int i = 0; i < len; i++) {
            uint8_t v = buf[i];
            if (v == 0x7e) {
                if (!g_hdlc_esc && g_hdlc_len > 18) {
                    /* Strip 2-byte CRC before 0x7E; find 0x9D start if preceded by 4/8-byte header */
                    int plen = g_hdlc_len - 2;
                    for (int off = 0; off <= 12 && off + 16 <= plen; off++) {
                        if (g_hdlc_frame[off] == 0x9d) {
                            int wc = (int)g_hdlc_frame[off + 4] - 0x13;
                            if (wc > 0 && wc <= 236 && off + (wc + 4) * 4 <= plen + 2) {
                                parse_qsh_9d_frame(g_hdlc_frame + off, plen - off);
                                break;
                            }
                        }
                    }
                }
                g_hdlc_len = 0;
                g_hdlc_esc = false;
                continue;
            }
            if (g_hdlc_esc) {
                if (g_hdlc_len < (int)sizeof(g_hdlc_frame))
                    g_hdlc_frame[g_hdlc_len++] = v ^ 0x20;
                g_hdlc_esc = false;
                continue;
            }
            if (v == 0x7d) {
                g_hdlc_esc = true;
                continue;
            }
            if (g_hdlc_len < (int)sizeof(g_hdlc_frame))
                g_hdlc_frame[g_hdlc_len++] = v;
        }
    }

    /* Pass 2: Also scan raw non-HDLC 0x9D QSH frames (when peripheral/libdiag strips HDLC) */
    if (!saw_7e) {
        for (int i = 0; i + 20 <= len; i++) {
            if (buf[i] == 0x9d) {
                int wc = (int)buf[i + 4] - 0x13;
                int flen = (wc + 4) * 4;
                if (wc > 0 && wc <= 236 && i + flen <= len) {
                    parse_qsh_9d_frame(buf + i, flen);
                    i += flen - 1;
                }
            }
        }
    }
    return 0;
}

/* Poll QMI NAS 0x0043 Get Cell Location Info for NR serving + LTE Intra-Freq + LTE Inter-Freq */
static void poll_qmi_cell_location(void) {
    FILE *fp = popen("/usr/bin/qmicli -d qrtr://3 --nas-get-cell-location-info 2>/dev/null", "r");
    if (!fp) return;

    enum { LOC_NONE = 0, LOC_LTE_INTRA = 1, LOC_LTE_INTER = 2, LOC_NR = 3 } sec = LOC_NONE;
    char line[256];
    uint32_t lte_arfcn = 0, lte_srv_pci = 9999, lte_pci = 9999;
    double lte_rsrp = 0, lte_rsrq = 0, lte_sinr = 0;
    bool lte_hrp = false, lte_hrq = false, lte_hsn = false, in_lte_cell = false;

    uint32_t nr_arfcn = 0, nr_pci = 9999;
    double nr_rsrp = 0, nr_rsrq = 0, nr_sinr = 0;
    bool nr_hrp = false, nr_hrq = false, nr_hsn = false, got_nr = false;

    uint64_t now_ms = monotonic_ms();

    #define FLUSH_LTE_CELL() do { \
        if (in_lte_cell && (sec == LOC_LTE_INTRA || sec == LOC_LTE_INTER) && \
            lte_pci <= 503 && lte_arfcn > 0) { \
            bool is_srv = (sec == LOC_LTE_INTRA && lte_srv_pci <= 503 && lte_pci == lte_srv_pci); \
            pthread_mutex_lock(&g_nbr_lock); \
            push_candidate_locked(lte_pci, lte_arfcn, 0, now_ms); \
            upsert_cell_locked(1, lte_pci, lte_arfcn, 0, ARFCN_EXACT, \
                               (sec == LOC_LTE_INTER), \
                               lte_hrp, lte_rsrp, lte_hrq, lte_rsrq, lte_hsn, lte_sinr, \
                               is_srv, false, now_ms); \
            pthread_mutex_unlock(&g_nbr_lock); \
        } \
        in_lte_cell = false; lte_pci = 9999; lte_hrp = lte_hrq = lte_hsn = false; \
    } while (0)

    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "Intrafrequency LTE Info")) {
            FLUSH_LTE_CELL();
            sec = LOC_LTE_INTRA;
            lte_arfcn = 0;
            lte_srv_pci = 9999;
        } else if (strstr(line, "Interfrequency LTE Info")) {
            FLUSH_LTE_CELL();
            sec = LOC_LTE_INTER;
            lte_arfcn = 0;
        } else if (strstr(line, "5GNR cell information") || strstr(line, "NR5G Cell Information") ||
                   strstr(line, "NR5G cell information")) {
            FLUSH_LTE_CELL();
            sec = LOC_NR;
            got_nr = true;
        } else if (strstr(line, "5GNR ARFCN:") || strstr(line, "NR5G ARFCN:")) {
            const char *q = strchr(line, '\'');
            if (q) nr_arfcn = (uint32_t)strtoul(q + 1, NULL, 10);
            if (nr_arfcn > 0) {
                pthread_mutex_lock(&g_nbr_lock);
                g_cur_nr_arfcn = nr_arfcn;
                pthread_mutex_unlock(&g_nbr_lock);
            }
        } else if (strstr(line, "Neighboring GSM") || strstr(line, "Neighboring WCDMA") ||
                   strstr(line, "UMTS Info") || strstr(line, "GERAN Info") || strstr(line, "CDMA Info")) {
            FLUSH_LTE_CELL();
            sec = LOC_NONE;
        } else if (sec == LOC_LTE_INTER && strstr(line, "Frequency [")) {
            FLUSH_LTE_CELL();
            lte_arfcn = 0;
        } else if ((sec == LOC_LTE_INTRA || sec == LOC_LTE_INTER) && strstr(line, "Cell [")) {
            FLUSH_LTE_CELL();
            in_lte_cell = true;
        } else if (sec == LOC_LTE_INTRA && strstr(line, "Serving Cell ID:")) {
            const char *q = strchr(line, '\'');
            if (q) lte_srv_pci = (uint32_t)strtoul(q + 1, NULL, 10);
        } else if ((sec == LOC_LTE_INTRA || sec == LOC_LTE_INTER) &&
                   strstr(line, "EUTRA Absolute RF Channel Number:")) {
            const char *q = strchr(line, '\'');
            if (q) lte_arfcn = (uint32_t)strtoul(q + 1, NULL, 10);
            if (sec == LOC_LTE_INTRA && lte_arfcn > 0) {
                pthread_mutex_lock(&g_nbr_lock);
                g_cur_lte_arfcn = lte_arfcn;
                pthread_mutex_unlock(&g_nbr_lock);
            }
        } else if (strstr(line, "Physical Cell ID:")) {
            const char *q = strchr(line, '\'');
            if (q) {
                uint32_t v = (uint32_t)strtoul(q + 1, NULL, 10);
                if (sec == LOC_NR) nr_pci = v;
                else if (in_lte_cell) lte_pci = v;
            }
        } else if (strstr(line, "RSRP:")) {
            const char *q = strchr(line, '\'');
            if (q) {
                double v = strtod(q + 1, NULL);
                if (sec == LOC_NR) { nr_rsrp = v; nr_hrp = true; }
                else if (in_lte_cell) { lte_rsrp = v; lte_hrp = true; }
            }
        } else if (strstr(line, "RSRQ:")) {
            const char *q = strchr(line, '\'');
            if (q) {
                double v = strtod(q + 1, NULL);
                if (sec == LOC_NR) { nr_rsrq = v; nr_hrq = true; }
                else if (in_lte_cell) { lte_rsrq = v; lte_hrq = true; }
            }
        } else if (strstr(line, "SNR:")) {
            const char *q = strchr(line, '\'');
            if (q) {
                double v = strtod(q + 1, NULL);
                if (sec == LOC_NR) { nr_sinr = v; nr_hsn = true; }
                else if (in_lte_cell) { lte_sinr = v; lte_hsn = true; }
            }
        }
    }

    FLUSH_LTE_CELL();
    #undef FLUSH_LTE_CELL

    if (got_nr && nr_pci <= 1007) {
        pthread_mutex_lock(&g_nbr_lock);
        if (lte_srv_pci > 503) {
            /* Pure 5G SA: clear any stale LTE serving flag from prior 4G session / sweep */
            g_cur_lte_ms = 0;
            for (int i = 0; i < MAX_LIVE_CELLS; i++) {
                if (g_cells[i].used && g_cells[i].rat == 1)
                    g_cells[i].is_serving = false;
            }
        }
        uint32_t use_arfcn = nr_arfcn > 0 ? nr_arfcn : g_cur_nr_arfcn;
        if (use_arfcn > 0) {
            push_candidate_locked(nr_pci, use_arfcn, 0, now_ms);
            upsert_cell_locked(0, nr_pci, use_arfcn, 0, ARFCN_EXACT, false,
                               nr_hrp, nr_rsrp, nr_hrq, nr_rsrq, nr_hsn, nr_sinr,
                               true, false, now_ms);
        }
        pthread_mutex_unlock(&g_nbr_lock);
    } else if (!got_nr && lte_srv_pci <= 503) {
        /* Pure 4G LTE: clear any stale NR serving flag from prior 5G session / sweep */
        pthread_mutex_lock(&g_nbr_lock);
        g_cur_nr_ms = 0;
        for (int i = 0; i < MAX_LIVE_CELLS; i++) {
            if (g_cells[i].used && g_cells[i].rat == 0)
                g_cells[i].is_serving = false;
        }
        pthread_mutex_unlock(&g_nbr_lock);
    }
    pclose(fp);
}

/* Poll active 5G NR & 4G LTE Carrier Aggregation SCCs via vendor QMI 0x000B (subcmd 0x24 & 0x25) */
static void poll_zte_ca_sccs(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send) {
    if (!cli || !fn_send) return;
    uint8_t req[0x408];
    uint8_t resp[0x40c];
    uint64_t now_ms = monotonic_ms();

    /* 1. NR5G SCCs (subcmd 0x24) */
    memset(req, 0, sizeof(req));
    memset(resp, 0, sizeof(resp));
    uint32_t subcmd = 0x24;
    memcpy(req, &subcmd, 4);
    if (fn_send(cli, 0x000B, req, 0x408, resp, 0x40c, 900) == 0) {
        int rlen = zte_response_len(0, resp, sizeof(resp));
        if (rlen >= 0x8b) {
            const uint8_t *p = resp + 0x08;
            int scc_num = p[0x8a];
            if (scc_num > 5) scc_num = 5;
            uint32_t single_scc_arfcn = 0;
            int active_nr_sccs = 0;
            pthread_mutex_lock(&g_nbr_lock);
            for (int i = 0; i < scc_num; i++) {
                uint32_t band = 0, arfcn = 0;
                uint16_t pci = 0;
                int16_t rsrp10 = 0, rsrq10 = 0, sinr10 = 0, rssi10 = 0;
                memcpy(&band,   p + 0x10 + i * 4, 4);
                memcpy(&arfcn,  p + 0x24 + i * 4, 4);
                memcpy(&rsrp10, p + 0x38 + i * 2, 2);
                memcpy(&rsrq10, p + 0x42 + i * 2, 2);
                memcpy(&sinr10, p + 0x4c + i * 2, 2);
                memcpy(&rssi10, p + 0x56 + i * 2, 2);
                memcpy(&pci,    p + 0x60 + i * 2, 2);
                uint8_t state = p[0x79 + i];
                if (band > 0 && band < 512 && state > 0 && pci <= 1007 && arfcn >= 100000) {
                    bool sig_ok = (rsrp10 > -1400 && rsrp10 != 0) || (rssi10 > -1200 && rssi10 != 0);
                    double rsrp = rsrp10 / 10.0;
                    double rsrq = rsrq10 / 10.0;
                    double sinr = sinr10 / 10.0;
                    bool hrp = sig_ok && (rsrp10 > -1400 && rsrp10 != 0 && rsrp <= -25.0);
                    bool hrq = sig_ok && (rsrq10 > -430 && rsrq10 != 0 && rsrq <= -1.0);
                    bool hsn = sig_ok && (sinr10 > -230 && sinr <= 50.0);
                    push_candidate_locked(pci, arfcn, band, now_ms);
                    upsert_cell_locked(0, pci, arfcn, band, ARFCN_EXACT,
                                       (g_cur_nr_arfcn > 0 && arfcn != g_cur_nr_arfcn),
                                       hrp, rsrp, hrq, rsrq, hsn, sinr, false, true, now_ms);
                    single_scc_arfcn = arfcn;
                    active_nr_sccs++;
                }
            }
            if (active_nr_sccs == 1)
                g_cur_nr_scc_arfcn = single_scc_arfcn;
            pthread_mutex_unlock(&g_nbr_lock);
        }
    }

    /* 2. LTE SCCs (subcmd 0x25) */
    memset(req, 0, sizeof(req));
    memset(resp, 0, sizeof(resp));
    subcmd = 0x25;
    memcpy(req, &subcmd, 4);
    if (fn_send(cli, 0x000B, req, 0x408, resp, 0x40c, 900) == 0) {
        int rlen = zte_response_len(0, resp, sizeof(resp));
        if (rlen >= 0xb5) {
            const uint8_t *p = resp + 0x08;
            int scc_num = p[0x60];
            if (scc_num > 6) scc_num = 6;
            pthread_mutex_lock(&g_nbr_lock);
            for (int i = 0; i < scc_num; i++) {
                uint32_t band = 0, earfcn = 0;
                uint16_t pci = 0;
                int32_t rsrp10 = 0, rsrq10 = 0, rssi10 = 0, sinr10 = 0;
                uint8_t state = p[0x67 + i];
                memcpy(&rsrp10, p + 0x00 + i * 4, 4);
                memcpy(&rsrq10, p + 0x18 + i * 4, 4);
                memcpy(&rssi10, p + 0x30 + i * 4, 4);
                memcpy(&sinr10, p + 0x48 + i * 4, 4);
                memcpy(&band,   p + 0x73 + i * 4, 4);
                memcpy(&earfcn, p + 0x8b + i * 4, 4);
                memcpy(&pci,    p + 0xa3 + i * 2, 2);
                if (band > 0 && band < 260 && state > 0 && pci <= 503 && earfcn > 0) {
                    bool sig_ok = (rsrp10 > -1400 && rsrp10 != 0) || (rssi10 > -1200 && rssi10 != 0);
                    double rsrp = rsrp10 / 10.0;
                    double rsrq = rsrq10 / 10.0;
                    double sinr = sinr10 / 10.0;
                    bool hrp = sig_ok && (rsrp10 > -1400 && rsrp10 != 0 && rsrp <= -25.0);
                    bool hrq = sig_ok && (rsrq10 > -430 && rsrq10 != 0 && rsrq <= -1.0);
                    bool hsn = sig_ok && (sinr10 > -230 && sinr <= 50.0);
                    push_candidate_locked(pci, earfcn, band, now_ms);
                    upsert_cell_locked(1, pci, earfcn, band, ARFCN_EXACT,
                                       (g_cur_lte_arfcn > 0 && earfcn != g_cur_lte_arfcn),
                                       hrp, rsrp, hrq, rsrq, hsn, sinr, false, true, now_ms);
                }
            }
            pthread_mutex_unlock(&g_nbr_lock);
        }
    }
}

static int cell_scope_rank_locked(const LiveNeighbor *c, uint64_t now_ms, const char **out_scope) {
    if (c->is_serving) {
        if (out_scope) *out_scope = "serving";
        return 0;
    }
    if (c->is_scc && now_ms >= c->last_scc_ms && (now_ms - c->last_scc_ms <= 8000ULL)) {
        if (out_scope) *out_scope = "scc";
        return 1;
    }
    if (c->rat == 0) {
        if (g_cur_nr_arfcn > 0 && c->arfcn > 0 && c->arfcn != g_cur_nr_arfcn) {
            uint32_t srv_b = infer_nr_band(g_cur_nr_arfcn);
            uint32_t cb = c->band > 0 ? c->band : infer_nr_band(c->arfcn);
            if (srv_b > 0 && cb == srv_b) {
                if (out_scope) *out_scope = "intra_band";
                return 3;
            }
            if (out_scope) *out_scope = "inter";
            return 2;
        }
        if (c->arfcn == 0 && c->from_ifreq) {
            if (out_scope) *out_scope = "inter";
            return 2;
        }
        if (out_scope) *out_scope = "intra";
        return 4;
    } else {
        /* LTE cell: if camped on 5G SA (no active LTE serving cell), cross-RAT LTE is inter! */
        bool nr_active = (g_cur_nr_arfcn > 0 && now_ms >= g_cur_nr_ms && (now_ms - g_cur_nr_ms <= 12000ULL));
        bool lte_active = (g_cur_lte_arfcn > 0 && now_ms >= g_cur_lte_ms && (now_ms - g_cur_lte_ms <= 12000ULL));
        if (nr_active && !lte_active) {
            if (out_scope) *out_scope = "inter";
            return 2;
        }
        if (g_cur_lte_arfcn > 0 && c->arfcn > 0 && c->arfcn != g_cur_lte_arfcn) {
            uint32_t srv_b = infer_lte_band(g_cur_lte_arfcn);
            uint32_t cb = c->band > 0 ? c->band : infer_lte_band(c->arfcn);
            if (srv_b > 0 && cb == srv_b) {
                if (out_scope) *out_scope = "intra_band";
                return 3;
            }
            if (out_scope) *out_scope = "inter";
            return 2;
        }
        if (c->arfcn == 0 && c->from_ifreq) {
            if (out_scope) *out_scope = "inter";
            return 2;
        }
        if (out_scope) *out_scope = "intra";
        return 4;
    }
}

static void write_neighbors_json(const char *out_path, bool streaming_active) {
    char tmp_path[280];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_path);
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return;

    /* Check if full-band deep sweep is active or in post-sweep retention hold */
    bool sweeping = false;
    bool sweep_hold = false;
    char sweep_step[128] = {0};
    FILE *sf = fopen("/tmp/u60-nbr-sweep", "r");
    if (sf) {
        sweeping = true;
        if (fgets(sweep_step, sizeof(sweep_step), sf)) {
            size_t sl = strlen(sweep_step);
            while (sl > 0 && (sweep_step[sl - 1] == '\n' || sweep_step[sl - 1] == '\r'))
                sweep_step[--sl] = '\0';
        }
        fclose(sf);
    } else {
        FILE *hf = fopen("/tmp/u60-nbr-sweep-hold", "r");
        if (hf) {
            char hbuf[32] = {0};
            if (fgets(hbuf, sizeof(hbuf), hf)) {
                long until_ts = strtol(hbuf, NULL, 10);
                if ((long)time(NULL) < until_ts)
                    sweep_hold = true;
            }
            fclose(hf);
        }
    }

    uint64_t now_ms = monotonic_ms();
    pthread_mutex_lock(&g_nbr_lock);

    /* Expire stale cells:
     *   - inter (cross-band / cross-RAT, rk == 2): 10 min (600s) so multi-band cells discovered via sweep or handover stay usable
     *   - intra_band (same band, different ARFCN, rk == 3): 3 min (180s)
     *   - intra (same ARFCN as serving, rk == 4): 25s (120s during sweep) so active carrier neighbors stay real-time
     */
    for (int i = 0; i < MAX_LIVE_CELLS; i++) {
        if (!g_cells[i].used) continue;
        int rk = cell_scope_rank_locked(&g_cells[i], now_ms, NULL);
        uint64_t ttl_ms = 25000ULL;
        if (rk == 2) ttl_ms = 600000ULL;
        else if (rk == 3) ttl_ms = 180000ULL;
        else if (sweeping || sweep_hold) ttl_ms = 120000ULL;
        if (now_ms >= g_cells[i].last_seen_ms && (now_ms - g_cells[i].last_seen_ms > ttl_ms))
            g_cells[i].used = false;
    }

    int order[MAX_LIVE_CELLS];
    const char *scopes[MAX_LIVE_CELLS];
    int n_order = 0;
    int intra_cnt = 0, intra_band_cnt = 0, inter_cnt = 0, scc_cnt = 0;
    uint32_t seen_bands[32];
    int band_cnt = 0;

    for (int i = 0; i < MAX_LIVE_CELLS; i++) {
        LiveNeighbor *c = &g_cells[i];
        if (!c->used || c->arfcn == 0) continue;
        const char *sc = "intra";
        int rk = cell_scope_rank_locked(c, now_ms, &sc);
        /* Ignore neighbor cells without valid RSRP or <= -120 dBm (noise floor / no signal) */
        if (!c->is_serving && (!c->has_rsrp || c->rsrp <= -119.5)) continue;

        order[n_order] = i;
        scopes[i] = sc;
        n_order++;

        if (rk == 1) scc_cnt++;
        else if (rk == 2) inter_cnt++;
        else if (rk == 3) intra_band_cnt++;
        else if (rk == 4) intra_cnt++;

        if (c->band > 0) {
            uint32_t bkey = ((uint32_t)c->rat << 16) | c->band;
            bool dup_b = false;
            for (int bi = 0; bi < band_cnt; bi++) {
                if (seen_bands[bi] == bkey) { dup_b = true; break; }
            }
            if (!dup_b && band_cnt < 32) seen_bands[band_cnt++] = bkey;
        }
    }

    /* Sort: serving cell at top, then ALL intra/inter/SCC neighbor cells strictly by RSRP descending */
    for (int a = 0; a < n_order; a++) {
        for (int b = a + 1; b < n_order; b++) {
            int ia = order[a], ib = order[b];
            LiveNeighbor *ca = &g_cells[ia];
            LiveNeighbor *cb = &g_cells[ib];
            bool swap = false;
            if (!ca->is_serving && cb->is_serving) swap = true;
            else if (ca->is_serving == cb->is_serving) {
                if (!ca->has_rsrp && cb->has_rsrp) swap = true;
                else if (ca->has_rsrp && cb->has_rsrp && cb->rsrp > ca->rsrp) swap = true;
                else if (ca->has_rsrp && cb->has_rsrp && cb->rsrp == ca->rsrp && cb->samples > ca->samples) swap = true;
            }
            if (swap) {
                int t = order[a]; order[a] = order[b]; order[b] = t;
            }
        }
    }

    fprintf(fp, "{\"ok\":true,\"engine\":\"u60-qsh-multiband-v2\",\"pid\":%d,\"streaming\":%s,"
                "\"sweeping\":%s,\"sweep_step\":",
            (int)getpid(), streaming_active ? "true" : "false",
            sweeping ? "true" : "false");
    json_escape_str(fp, sweep_step);
    fprintf(fp, ",\"qsh_frames\":%llu,\"diag_bytes\":%llu,\"updated_ms\":%llu,"
                "\"intra_count\":%d,\"intra_band_count\":%d,\"inter_count\":%d,\"scc_count\":%d,\"band_count\":%d,\"cells\":[",
            (unsigned long long)g_qsh_frames,
            (unsigned long long)g_cb_bytes,
            (unsigned long long)now_ms,
            intra_cnt, intra_band_cnt, inter_cnt, scc_cnt, band_cnt);

    bool first = true;
    for (int k = 0; k < n_order; k++) {
        int idx = order[k];
        LiveNeighbor *c = &g_cells[idx];
        if (!first) fputc(',', fp);
        first = false;
        uint64_t age_ms = (now_ms >= c->last_seen_ms) ? (now_ms - c->last_seen_ms) : 0;
        fprintf(fp, "{\"rat\":\"%s\",\"serving\":%s,\"scope\":\"%s\",\"pci\":%u,\"arfcn\":%u,\"band\":%u,"
                    "\"samples\":%u,\"age_ms\":%llu",
                c->rat == 0 ? "NR5G" : "LTE",
                c->is_serving ? "true" : "false",
                scopes[idx],
                c->pci, c->arfcn, c->band, c->samples,
                (unsigned long long)age_ms);
        if (c->has_rsrp) fprintf(fp, ",\"rsrp\":%.1f", c->rsrp);
        else fprintf(fp, ",\"rsrp\":null");
        if (c->has_rsrq) fprintf(fp, ",\"rsrq\":%.1f", c->rsrq);
        else fprintf(fp, ",\"rsrq\":null");
        if (c->has_sinr) fprintf(fp, ",\"sinr\":%.1f", c->sinr);
        else fprintf(fp, ",\"sinr\":null");
        fputc('}', fp);
    }

    fprintf(fp, "]}\n");
    pthread_mutex_unlock(&g_nbr_lock);
    fclose(fp);
    rename(tmp_path, out_path);
}

static bool j_extract_num(const char *obj, const char *end, const char *key, double *out) {
    char pat[48];
    int plen = snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = obj;
    while ((p = strstr(p, pat)) != NULL && p < end) {
        p += plen;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || strncmp(p, "null", 4) == 0) return false;
        char *ep = NULL;
        double v = strtod(p, &ep);
        if (ep && ep > p) { *out = v; return true; }
        return false;
    }
    return false;
}

static void seed_neighbors_from_json(const char *json_path) {
    if (!json_path) return;
    FILE *fp = fopen(json_path, "r");
    if (!fp) return;
    char *buf = (char *)calloc(1, 65536);
    if (!buf) { fclose(fp); return; }
    size_t n = fread(buf, 1, 65535, fp);
    fclose(fp);
    if (n < 32) { free(buf); return; }

    double upd_d = 0;
    if (!j_extract_num(buf, buf + n, "updated_ms", &upd_d) || upd_d <= 0) {
        free(buf);
        return;
    }
    uint64_t prev_upd_ms = (uint64_t)upd_d;
    uint64_t now_ms = monotonic_ms();
    if (now_ms < prev_upd_ms || (now_ms - prev_upd_ms) > 600000ULL) {
        free(buf);
        return;
    }

    const char *cp = strstr(buf, "\"cells\":[");
    if (!cp) { free(buf); return; }
    cp += 9;

    pthread_mutex_lock(&g_nbr_lock);
    int idx = 0;
    while (idx < MAX_LIVE_CELLS && (cp = strchr(cp, '{')) != NULL) {
        const char *ce = strchr(cp, '}');
        if (!ce) break;
        double pci_d = -1, arfcn_d = 0, band_d = 0, age_d = 0, rsrp_d = 0, rsrq_d = 0, sinr_d = 0, samp_d = 1;
        bool hrp = j_extract_num(cp, ce, "rsrp", &rsrp_d);
        bool hrq = j_extract_num(cp, ce, "rsrq", &rsrq_d);
        bool hsn = j_extract_num(cp, ce, "sinr", &sinr_d);
        j_extract_num(cp, ce, "pci", &pci_d);
        j_extract_num(cp, ce, "arfcn", &arfcn_d);
        j_extract_num(cp, ce, "band", &band_d);
        j_extract_num(cp, ce, "age_ms", &age_d);
        j_extract_num(cp, ce, "samples", &samp_d);

        int rat = (strstr(cp, "\"rat\":\"LTE\"") && strstr(cp, "\"rat\":\"LTE\"") < ce) ? 1 : 0;
        uint32_t pci = (pci_d >= 0) ? (uint32_t)pci_d : 9999;
        uint32_t arfcn = (arfcn_d > 0) ? (uint32_t)arfcn_d : 0;
        uint32_t band = (band_d > 0) ? (uint32_t)band_d : 0;
        uint64_t age_prev = (age_d > 0) ? (uint64_t)age_d : 0;
        uint64_t seen_ms = (prev_upd_ms > age_prev) ? (prev_upd_ms - age_prev) : 1;

        if (pci <= 1007 && arfcn > 0 && hrp && rsrp_d > -119.5 &&
            now_ms >= seen_ms && (now_ms - seen_ms) <= 600000ULL) {
            LiveNeighbor *c = &g_cells[idx++];
            memset(c, 0, sizeof(*c));
            c->used = true;
            c->rat = rat;
            c->pci = pci;
            c->arfcn = arfcn;
            c->band = band ? band : (rat == 0 ? infer_nr_band(arfcn) : infer_lte_band(arfcn));
            c->rsrp_ring[0] = rsrp_d;
            c->rsrp_cnt = 1;
            c->rsrp_pos = 1;
            c->rsrp = rsrp_d;
            c->has_rsrp = true;
            c->rsrq = rsrq_d;
            c->has_rsrq = hrq;
            c->sinr = sinr_d;
            c->has_sinr = hsn;
            c->from_ifreq = (strstr(cp, "\"scope\":\"inter\"") && strstr(cp, "\"scope\":\"inter\"") < ce);
            c->samples = (samp_d >= 1) ? (uint32_t)samp_d : 1;
            c->last_seen_ms = seen_ms;
        }
        cp = ce + 1;
    }
    pthread_mutex_unlock(&g_nbr_lock);
    free(buf);
}

static int cmd_stream_neighbors(const char *out_json, const char *active_file, int idle_sec) {
    /* Detach from rpcd / uhttpd CGI process group & pipes so LuCI ubus file.exec never kills or blocks us */
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    setsid();
    for (int fd = 3; fd < 64; fd++)
        close(fd);

    int callback_fd = lock_diag_callback();
    if (callback_fd < 0) return 1;

    /* Reload recent cross-band / multi-band cells from prior session (up to 10 min retention) */
    seed_neighbors_from_json(out_json);

    bool started_dr = false;
    pid_t dr_pid = ensure_diag_router(&started_dr);

    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);

    Diag_LSM_Init_fn pInit = dh ? (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init") : NULL;
    Diag_LSM_DeInit_fn pDeInit = dh ? (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit") : NULL;
    diag_register_callback_fn pRegCb = dh ? (diag_register_callback_fn)dlsym(dh, "diag_register_callback") : NULL;
    diag_switch_logging_fn pSwitch = dh ? (diag_switch_logging_fn)dlsym(dh, "diag_switch_logging") : NULL;
    diag_callback_send_data_fn pSendRaw = dh ? (diag_callback_send_data_fn)dlsym(dh, "diag_callback_send_data") : NULL;
    diag_callback_send_data_hdlc_fn pSendHdlc = dh ? (diag_callback_send_data_hdlc_fn)dlsym(dh, "diag_callback_send_data_hdlc") : NULL;

    /* Also open vendor QMI 0x000B client once for zero-overhead active CA SCell polling */
    QmiContext zte = {0};
    char zte_err[128] = {0};
    open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                     1, 3, 5, &zte,
                     zte_err, sizeof(zte_err));

    bool diag_ok = false;
    uint8_t raw_cmd[196];
    int raw_len = 0;
    /* Unescape k_qtrace_hdlc (strip CRC+0x7E) so we can send via both raw and hdlc callback APIs */
    bool esc = false;
    for (size_t i = 0; i < sizeof(k_qtrace_hdlc); i++) {
        uint8_t b = k_qtrace_hdlc[i];
        if (b == 0x7e) break;
        if (esc) { raw_cmd[raw_len++] = b ^ 0x20; esc = false; continue; }
        if (b == 0x7d) { esc = true; continue; }
        raw_cmd[raw_len++] = b;
    }
    if (raw_len > 2) raw_len -= 2; /* remove 16-bit CRC for non-HDLC API */

    if (pInit && pRegCb && pSwitch && pInit(NULL) != 0) {
        pRegCb(on_diag_stream_cb, NULL);
        pSwitch(DIAG_CALLBACK_MODE, NULL);
        usleep(150000);
        if (pSendHdlc)
            pSendHdlc(0, (unsigned char *)k_qtrace_hdlc, (int)sizeof(k_qtrace_hdlc));
        if (pSendRaw && raw_len > 0)
            pSendRaw(0, raw_cmd, raw_len);
        diag_ok = true;
    }

    uint64_t last_qmi_poll = 0;
    uint64_t last_rearm = monotonic_ms();

    while (!g_stop) {
        /* Never idle-exit while a full-band deep sweep is running */
        bool in_sweep = (access("/tmp/u60-nbr-sweep", F_OK) == 0);
        if (!in_sweep) {
            struct stat st;
            time_t now_s = time(NULL);
            if (stat(active_file, &st) == 0) {
                if (idle_sec > 0 && (now_s - st.st_mtime) > idle_sec)
                    break;
            } else if (idle_sec > 0) {
                break;
            }
        }

        uint64_t now_ms = monotonic_ms();
        uint64_t qmi_interval = in_sweep ? 900ULL : 2000ULL;
        if (now_ms - last_qmi_poll >= qmi_interval) {
            poll_qmi_cell_location();
            poll_zte_ca_sccs(zte.client, zte.send);
            last_qmi_poll = now_ms;
        }
        /* Re-send QSH subscription every 5s (or 2s during deep sweep) across RRC/RAT transitions */
        uint64_t rearm_interval = in_sweep ? 2200ULL : 5000ULL;
        if (diag_ok && (now_ms - last_rearm >= rearm_interval)) {
            if (pSendHdlc)
                pSendHdlc(0, (unsigned char *)k_qtrace_hdlc, (int)sizeof(k_qtrace_hdlc));
            if (pSendRaw && raw_len > 0)
                pSendRaw(0, raw_cmd, raw_len);
            last_rearm = now_ms;
        }

        write_neighbors_json(out_json, diag_ok);
        usleep(in_sweep ? 500000 : 800000);
    }

    close_qmi_service(&zte);
    if (diag_ok) {
        pSwitch(DIAG_NO_LOGGING_MODE, NULL);
        if (pDeInit) pDeInit();
    }
    close(callback_fd);
    write_neighbors_json(out_json, false);
    stop_diag_router_if_ours(started_dr, dr_pid);
    return 0;
}

/* -------------------- 7b. 4G/5G RRC & NAS signalling capture via vendor zlog -------------------- */
#define SIG_ZLOG_MAX      0x3f8
/* DCI records are not constrained by the ZLOG transport's 1016-byte limit. */
#define SIG_SEGMENT_MAX   4096u
#define SIG_JOIN_MAX      (SIG_SEGMENT_MAX * 7)
#define SIG_DEFAULT_LIMIT 2000
#define SIG_DEDUP_RING    32

typedef struct {
    uint16_t log_id;
    uint8_t log_type;
    const char *rat;
    const char *layer;
    const char *direction;
    size_t last_len;
    uint8_t last_data[SIG_ZLOG_MAX];
} SigSource;

#define SIG_ASM_SLOTS 4

typedef struct {
    uint8_t parts[6][SIG_SEGMENT_MAX];
    size_t part_len[6];
    uint32_t pci;
    uint32_t arfcn;
    uint32_t pdu_id;
    uint32_t version;
    uint8_t seg_mask;
    bool in_use;
    uint64_t last_used;
} SigAsmSlot;

typedef struct {
    SigAsmSlot slots[SIG_ASM_SLOTS];
    uint8_t joined[SIG_JOIN_MAX];
    uint64_t seq;
} SigAssembler;

typedef struct {
    uint16_t log_id;
    uint16_t rlen;
    uint64_t qxdm_ts;
    uint32_t fnv32;
} SigDedupEntry;

typedef struct {
    bool valid, has_cause;
    uint8_t psi, pti, cause;
    uint8_t five_qi[256];
    size_t qi_count;
    char dnn[101];
} SigSession;

typedef struct {
    const char *rat;
    const char *layer;
    const char *direction;
    const char *channel;
    const char *name;
    const uint8_t *payload;
    size_t payload_len;
    uint32_t version;
    uint32_t arfcn;
    uint32_t pci;
    uint32_t pdu_id;
    int segment_id;
    bool emit;
    bool truncated;
    bool incomplete_segments;
    uint8_t seg_mask;
    uint8_t missing_mask;
    size_t declared_payload_len;
    SigSession session;
} SigParsed;

static uint16_t sig_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t sig_fnv1a32(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619U;
    }
    return h;
}

static void sig_json_escape_str(FILE *fp, const char *s) {
    fputc('"', fp);
    if (s) {
        for (; *s; s++) {
            unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\') {
                fputc('\\', fp);
                fputc((int)c, fp);
            } else if (c == '\n') {
                fputs("\\n", fp);
            } else if (c == '\r') {
                fputs("\\r", fp);
            } else if (c == '\t') {
                fputs("\\t", fp);
            } else if (c < 0x20) {
                fprintf(fp, "\\u%04x", (unsigned)c);
            } else {
                fputc((int)c, fp);
            }
        }
    }
    fputc('"', fp);
}

static void sig_hex_json(FILE *fp, const uint8_t *p, size_t n) {
    static const char hex[] = "0123456789abcdef";
    fputc('"', fp);
    for (size_t i = 0; i < n; i++) {
        fputc(hex[p[i] >> 4], fp);
        fputc(hex[p[i] & 0x0f], fp);
    }
    fputc('"', fp);
}

static const char *sig_nr_channel(uint32_t ver, uint32_t pdu) {
    bool modern = (ver == 0x14 || ver == 0x17 || ver == 0x18 || ver == 0x1a || ver == 0x1c);
    if (pdu == 1) return "BCCH_BCH";
    if (pdu == 2) return "BCCH_DL_SCH";
    if (pdu == 3) return "DL_CCCH";
    if (pdu == 4) return "DL_DCCH";
    if (modern && pdu == 5) return "MCCH";
    if ((!modern && pdu == 5) || (modern && pdu == 6)) return "PCCH";
    if ((!modern && pdu == 6) || (modern && pdu == 7)) return "UL_CCCH";
    if ((!modern && pdu == 7) || (modern && pdu == 8)) return "UL_CCCH1";
    if ((!modern && pdu == 8) || (modern && (pdu == 9 || (ver == 0x1c && pdu == 10)))) return "UL_DCCH";
    if ((ver == 0x14 || ver == 0x17 || ver == 0x18) && pdu == 10) return "RRC_RECONF";
    if ((ver == 0x14 || ver == 0x17 || ver == 0x18) && pdu == 11) return "RRC_RECONF_COMPLETE";
    if ((ver == 0x1a || ver == 0x1c) && pdu == 11) return "RRC_RECONF";
    if ((ver == 0x1a || ver == 0x1c) && pdu == 12) return "RRC_RECONF_COMPLETE";
    if (!modern && pdu == 9) return "RRC_RECONF";
    if (!modern && pdu == 10) return "RRC_RECONF_COMPLETE";
    if ((ver == 0x1a || ver == 0x1c) && pdu == 22) return "SIB5";
    if (pdu == 36) return "RADIO_BEARER_CONFIG";
    return NULL;
}

static const char *sig_lte_channel(uint32_t ver, uint32_t pdu) {
    if (ver == 9 || ver == 12) {
        static const char *const m[] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
            "BCCH_BCH", "BCCH_DL_SCH", "MCCH", "PCCH", "DL_CCCH", "DL_DCCH", "UL_CCCH", "UL_DCCH" };
        return pdu < sizeof(m) / sizeof(m[0]) ? m[pdu] : NULL;
    }
    if (ver == 19 || ver == 26 || ver == 27 || ver == 29 || ver == 30 || ver == 31) {
        switch (pdu) {
            case 1: return "BCCH_BCH"; case 3: return "BCCH_DL_SCH";
            case 6: return "MCCH"; case 7: return "PCCH";
            case 8: return "DL_CCCH"; case 9: return "DL_DCCH";
            case 10: return "UL_CCCH"; case 11: return "UL_DCCH";
            case 45: return "BCCH_BCH_NB"; case 46: return "BCCH_DL_SCH_NB";
            case 47: return "PCCH_NB"; case 48: return "DL_CCCH_NB";
            case 49: return "DL_DCCH_NB"; case 50: return "UL_CCCH_NB";
            case 52: return "UL_DCCH_NB";
        }
        return NULL;
    }
    if (ver == 14 || ver == 15 || ver == 16 || ver == 20 || ver == 24 || ver == 25) {
        switch (pdu) {
            case 1: return "BCCH_BCH"; case 2: return "BCCH_DL_SCH";
            case 4: return "MCCH"; case 5: return "PCCH";
            case 6: return "DL_CCCH"; case 7: return "DL_DCCH";
            case 8: return "UL_CCCH"; case 9: return "UL_DCCH";
        }
        if (ver == 20 || ver == 24 || ver == 25) {
            switch (pdu) {
                case 54: return "BCCH_BCH_NB"; case 55: return "BCCH_DL_SCH_NB";
                case 56: return "PCCH_NB"; case 57: return "DL_CCCH_NB";
                case 58: return "DL_DCCH_NB"; case 59: return "UL_CCCH_NB";
                case 61: return "UL_DCCH_NB";
            }
        }
        return NULL;
    }
    if (ver == 2 || ver == 3 || ver == 4 || ver == 6 || ver == 7 || ver == 8 || ver == 13 || ver == 22) {
        static const char *const m[] = { NULL, "BCCH_BCH", "BCCH_DL_SCH", "MCCH", "PCCH",
            "DL_CCCH", "DL_DCCH", "UL_CCCH", "UL_DCCH" };
        return pdu < sizeof(m) / sizeof(m[0]) ? m[pdu] : NULL;
    }
    return NULL;
}

static const char *sig_rrc_name(const char *rat, const char *channel) {
    if (!channel) return "RRC OTA";
    if (strstr(channel, "PCCH")) return "paging";
    if (strstr(channel, "BCCH_BCH")) return strcmp(rat, "NR") == 0 ? "masterInformationBlock" : "mib";
    if (strstr(channel, "BCCH_DL_SCH")) return "systemInformation";
    if (strcmp(channel, "RRC_RECONF") == 0) return "rrcReconfiguration";
    if (strcmp(channel, "RRC_RECONF_COMPLETE") == 0) return "rrcReconfigurationComplete";
    if (strcmp(channel, "RADIO_BEARER_CONFIG") == 0) return "nr-RadioBearerConfig";
    if (strcmp(channel, "SIB1") == 0) return "sib1";
    if (strcmp(channel, "SIB2") == 0) return "sib2";
    if (strcmp(channel, "SIB3") == 0) return "sib3";
    if (strcmp(channel, "SIB4") == 0) return "sib4";
    if (strcmp(channel, "SIB5") == 0) return "sib5";
    if (strcmp(channel, "SIB6") == 0) return "sib6";
    if (strcmp(channel, "SIB7") == 0) return "sib7";
    if (strcmp(channel, "SIB8") == 0) return "sib8";
    if (strcmp(channel, "SIB9") == 0) return "sib9";
    return channel;
}

static bool sig_channel_uplink(const char *channel) {
    return channel && (strncmp(channel, "UL_", 3) == 0 || strcmp(channel, "RRC_RECONF_COMPLETE") == 0);
}

static SigAsmSlot *sig_asm_find_slot(SigAssembler *a, const SigParsed *p, bool create) {
    SigAsmSlot *match = NULL, *free_slot = NULL, *lru_slot = &a->slots[0];
    for (size_t i = 0; i < SIG_ASM_SLOTS; i++) {
        SigAsmSlot *s = &a->slots[i];
        if (s->in_use) {
            if (s->pci == p->pci && s->arfcn == p->arfcn &&
                s->pdu_id == p->pdu_id && s->version == p->version) {
                match = s;
                break;
            }
            if (s->last_used < lru_slot->last_used) lru_slot = s;
        } else if (!free_slot) {
            free_slot = s;
        }
    }
    if (match) return match;
    if (!create) return NULL;
    SigAsmSlot *dst = free_slot ? free_slot : lru_slot;
    memset(dst, 0, sizeof(*dst));
    dst->in_use = true;
    dst->pci = p->pci;
    dst->arfcn = p->arfcn;
    dst->pdu_id = p->pdu_id;
    dst->version = p->version;
    return dst;
}

static void sig_incomplete_segment(SigAsmSlot *s, SigParsed *p) {
    p->incomplete_segments = true;
    p->emit = true;
    if (!p->truncated)
        p->name = p->payload_len > SIG_SEGMENT_MAX ? "RRC OTA (segment overflow)"
                                                  : "RRC OTA (incomplete segments)";
    if (s) memset(s, 0, sizeof(*s));
}

static bool sig_store_segment(SigAssembler *a, const SigParsed *p) {
    if (p->segment_id < 1 || p->segment_id > 6 || !p->payload_len ||
        p->payload_len > SIG_SEGMENT_MAX) return false;
    SigAsmSlot *s = sig_asm_find_slot(a, p, true);
    if (!s) return false;
    if (p->segment_id == 1) {
        memset(s->part_len, 0, sizeof(s->part_len));
        s->seg_mask = 0;
    }
    memcpy(s->parts[p->segment_id - 1], p->payload, p->payload_len);
    s->part_len[p->segment_id - 1] = p->payload_len;
    s->seg_mask |= (uint8_t)(1u << (p->segment_id - 1));
    s->last_used = ++a->seq;
    return true;
}

static void sig_join_segments(SigAssembler *a, SigParsed *p) {
    SigAsmSlot *s = sig_asm_find_slot(a, p, false);
    p->seg_mask = s ? s->seg_mask : 0;
    uint8_t expected = 1;
    while (expected < p->seg_mask) expected = (uint8_t)((expected << 1) | 1u);
    p->missing_mask = (uint8_t)(expected & ~p->seg_mask);
    if (!s || p->missing_mask || !p->payload_len || p->payload_len > SIG_SEGMENT_MAX) {
        sig_incomplete_segment(s, p);
        return;
    }
    size_t pos = 0;
    for (int i = 0; i < 6 && (s->seg_mask & (1u << i)); i++) {
        size_t len = s->part_len[i];
        if (!len || len > sizeof(s->parts[i]) || len > sizeof(a->joined) - p->payload_len - pos) {
            sig_incomplete_segment(s, p);
            p->name = "RRC OTA (reassembly overflow)";
            return;
        }
        memcpy(a->joined + pos, s->parts[i], len);
        pos += len;
    }
    memcpy(a->joined + pos, p->payload, p->payload_len);
    p->payload = a->joined;
    p->payload_len += pos;
    memset(s, 0, sizeof(*s));
}

static void sig_parse_rrc(const SigSource *src, const uint8_t *raw, size_t raw_len,
                          SigAssembler *assembler, SigParsed *p) {
    p->rat = src->rat;
    p->layer = "RRC";
    p->payload = raw;
    p->payload_len = raw_len;
    p->channel = "RAW";
    p->name = "RRC OTA (raw)";
    p->segment_id = -1;
    if (raw_len < 16) return;
    const uint8_t *b = raw + 12;
    size_t blen = raw_len - 12;
    size_t off = 0;

    if (src->log_id == 0xB821) {
        if (blen < 4) return;
        p->version = get_le32(b);
        if (p->version == 0x09) off = 24;
        else if (p->version == 0x0c || p->version == 0x0e) off = 23;
        else if (p->version == 0x11) off = 31;
        else if (p->version == 0x13 || p->version == 0x14 || p->version == 0x19) off = 32;
        else if (p->version == 0x17 || p->version == 0x18 || p->version == 0x1a || p->version == 0x1c) off = 35;
        else return;
        if (blen < off) return;
        p->pci = sig_le16(b + 7);
        if (p->version >= 0x11) {
            p->arfcn = get_le32(b + 17);
            p->pdu_id = b[24];
        } else if (p->version == 0x0c || p->version == 0x0e) {
            p->arfcn = get_le32(b + 9);
            p->pdu_id = b[16];
        } else {
            p->arfcn = get_le32(b + 9);
            p->pdu_id = b[15];
        }
        size_t len_off = (p->version >= 0x11) ? 29 : ((p->version == 0x0c || p->version == 0x0e) ? 21 : 20);
        uint16_t declared = sig_le16(b + len_off);
        p->segment_id = (off == 35) ? b[34] : 0;
        p->payload = b + off;
        p->payload_len = blen - off;
        p->declared_payload_len = declared;
        p->truncated = declared > p->payload_len;
        if (!p->truncated) p->payload_len = declared;
        p->channel = sig_nr_channel(p->version, p->pdu_id);
    } else {
        p->version = b[0];
        if (p->version >= 30) off = 24;
        else if (p->version >= 25) off = 21;
        else if (p->version >= 8) off = 19;
        else if (p->version >= 5) off = 17;
        else off = 13;
        if (blen < off) return;
        if (p->version >= 25) {
            p->pci = sig_le16(b + 6);
            p->arfcn = get_le32(b + 8);
            p->pdu_id = b[14];
            p->segment_id = p->version >= 30 ? b[23] : 0;
        } else {
            p->pci = sig_le16(b + 4);
            p->arfcn = p->version >= 8 ? get_le32(b + 6) : sig_le16(b + 6);
            p->pdu_id = p->version >= 8 ? b[12] : b[10];
            p->segment_id = 0;
        }
        size_t len_off = p->version >= 25 ? 19 : (p->version >= 8 ? 17 : (p->version >= 5 ? 15 : 11));
        uint16_t declared = sig_le16(b + len_off);
        p->payload = b + off;
        p->payload_len = blen - off;
        p->declared_payload_len = declared;
        p->truncated = declared > p->payload_len;
        if (!p->truncated) p->payload_len = declared;
        p->channel = sig_lte_channel(p->version, p->pdu_id);
    }

    if (!p->channel) {
        p->channel = "UNKNOWN";
        p->name = "RRC OTA (unsupported PDU/version)";
        p->direction = "unknown";
    } else {
        p->name = sig_rrc_name(p->rat, p->channel);
        p->direction = sig_channel_uplink(p->channel) ? "uplink" : "downlink";
    }
    if (p->truncated) p->name = "RRC OTA (truncated)";
    if (!p->segment_id) return;
    if (!p->truncated && p->segment_id == 7) {
        sig_join_segments(assembler, p);
    } else if (!p->truncated && sig_store_segment(assembler, p)) {
        p->emit = false;
    } else {
        /* A rejected segment must not leave a prefix for a later final fragment. */
        SigAsmSlot *s = sig_asm_find_slot(assembler, p, false);
        p->seg_mask = s && p->segment_id != 1 ? s->seg_mask : 0;
        if (p->segment_id >= 1 && p->segment_id <= 6) {
            p->seg_mask &= (uint8_t)~(1u << (p->segment_id - 1));
            p->missing_mask = (uint8_t)(((1u << p->segment_id) - 1u) & ~p->seg_mask);
        }
        sig_incomplete_segment(s, p);
    }
}

static const char *sig_5gsm_direction(uint8_t mt) {
    switch (mt) {
        case 0xc1:
        case 0xc6:
        case 0xc9:
        case 0xcc:
        case 0xcd:
        case 0xd1:
        case 0xd4:
            return "uplink";
        case 0xc2:
        case 0xc3:
        case 0xc5:
        case 0xc7:
        case 0xca:
        case 0xcb:
        case 0xd2:
        case 0xd3:
            return "downlink";
        default:
            return NULL;
    }
}

/* TS 24.501 §8.3: allowed optional IEIs for each message, including the
 * high nibble of Type 1 TV IEs. An unknown IE has no trusted width here. */
static const char *sig_optional_ies(uint8_t mt) {
    switch (mt) {
    case 0xc1: return "\x90\xa0\x28\x55\xb0\x39\x7b\x66\x6e\x6f\x74\x1f\x29\x72\x70\x34\x35";
    case 0xc2: return "\x59\x29\x56\x22\x80\x75\x78\x79\x7b\x25\x17\x18\x77\xc0\x66\x1f\x72\x71";
    case 0xc3: return "\x37\xf0\x78\x61\x7b\x1d\x72";
    case 0xc5: case 0xc6: case 0xcd: case 0xd2: return "\x7b";
    case 0xc7: return "\x78\x7b";
    case 0xc9: return "\x28\x59\x55\xb0\x13\x7a\x79\x75\x7b\x74\x66\x1f\x70\x72";
    case 0xca: return "\x37\x61\x7b\x1d";
    case 0xcb: return "\x59\x2a\x56\x80\x7a\x75\x79\x7b\x77\x66\x74\x1e\x1f\x71\x72";
    case 0xcc: return "\x7b\x74";
    case 0xd1: case 0xd4: return "\x59\x7b";
    case 0xd3: return "\x37\x78\x61\x7b\xd0\x72";
    case 0xd6: return "";
    default: return NULL;
    }
}

static size_t sig_be16(const uint8_t *b) { return (size_t)b[0] << 8 | b[1]; }

static bool sig_dnn(const uint8_t *b, size_t n, char out[101]) {
    if (!n || n > 100) return false;
    size_t used = 0;
    while (n) {
        size_t len = *b++; n--;
        if (!len || len > 63 || len > n || b[0] == '-' || b[len-1] == '-') return false;
        if (used) out[used++] = '.';
        for (size_t i = 0; i < len; i++) {
            uint8_t ch = b[i];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-')) return false;
            out[used++] = (char)ch;
        }
        b += len; n -= len;
    }
    out[used] = 0;
    return true;
}

static bool sig_flow_desc(const uint8_t *b, size_t n, SigSession *s) {
    if (!n) return false;
    while (n) {
        if (n < 3 || !b[0] || (b[0] & 0xc0) || (b[1] & 31) || (b[2] & 0x80)) return false;
        unsigned op = b[1] >> 5, count = b[2] & 63;
        bool has_list = (b[2] & 0x40) != 0;
        if (op < 1 || op > 3 || (op == 1 && (!has_list || !count)) ||
            (op == 2 && (has_list || count))) return false;
        b += 3; n -= 3;
        for (unsigned i = 0; i < count; i++) {
            if (n < 2) return false;
            unsigned id = b[0], len = b[1];
            static const unsigned widths[] = {0,1,3,3,3,3,2,1};
            if (len > n - 2 || (id && id < sizeof(widths)/sizeof(*widths) && len != widths[id])) return false;
            if (id == 1 && !memchr(s->five_qi, b[2], s->qi_count))
                s->five_qi[s->qi_count++] = b[2];
            b += 2 + len; n -= 2 + len;
        }
    }
    return true;
}

/* Walk complete IEs only. 0x59 is the old PSI in UL transport and a cause
 * in the applicable SM messages. Opaque container contents stay opaque. */
static bool sig_ies(const uint8_t *b, size_t n, const char *allowed, bool transport, SigSession *s) {
    bool seen[256] = {false};
    while (n) {
        unsigned tag = *b++; n--;
        if (tag >= 0x80) tag &= 0xf0;
        if (!tag || !strchr(allowed, tag) || seen[tag]) return false;
        seen[tag] = true;
        if (tag >= 0x80) continue;
        size_t len;
        if (tag == 0x59 || tag == 0x56 || tag == 0x12 || tag == 0x58) len = 1;
        else if (tag == 0x55 || tag == 0x13) len = 2;
        else if (tag >= 0x70) {
            if (n < 2) return false;
            len = sig_be16(b); b += 2; n -= 2;
        } else {
            if (!n) return false;
            len = *b++; n--;
        }
        if (len > n) return false;
        if (tag == 0x59 && !transport) { s->has_cause = true; s->cause = b[0]; }
        if (tag == 0x79 && !sig_flow_desc(b, len, s)) return false;
        if (tag == 0x25 && !sig_dnn(b, len, s->dnn)) return false;
        b += len; n -= len;
    }
    return true;
}

static void sig_write_session(FILE *fp, const SigSession *s) {
    if (!s->valid) return;
    fprintf(fp, ",\"psi\":%u,\"pti\":%u", s->psi, s->pti);
    if (s->has_cause) {
        /* TS 24.501 §9.11.4.2, matching the bundled FGSMCause dictionary. */
        static const char *const labels[] = {
            [8] = "Operator determined barring", [23] = "UE security capabilities mismatch",
            [24] = "Security mode rejected, unspecified", [26] = "Insufficient resources",
            [27] = "Missing or unknown DNN", [28] = "Unknown PDU session type",
            [29] = "User authentication or authorization failed", [31] = "Request rejected, unspecified",
            [32] = "Service option not supported", [33] = "Requested service option not subscribed",
            [35] = "PTI already in use", [36] = "Regular deactivation", [38] = "Network failure",
            [39] = "Reactivation requested", [41] = "Semantic error in the TFT operation",
            [42] = "Syntactical error in the TFT operation", [43] = "Invalid PDU session identity",
            [44] = "Semantic errors in packet filter(s)", [45] = "Syntactical error in packet filter(s)",
            [46] = "Out of LADN service area", [47] = "PTI mismatch",
            [50] = "PDU session type IPv4 only allowed", [51] = "PDU session type IPv6 only allowed",
            [54] = "PDU session does not exist", [57] = "PDU session type IPv4v6 only allowed",
            [58] = "PDU session type Unstructured only allowed", [59] = "Unsupported 5QI value",
            [60] = "PDU session type Ethernet only allowed", [67] = "Insufficient resources for specific slice and DNN",
            [68] = "Not supported SSC mode", [69] = "Insufficient resources for specific slice",
            [70] = "Missing or unknown DNN in a slice", [81] = "Invalid PTI value",
            [82] = "Maximum data rate per UE for user-plane integrity protection is too low",
            [83] = "Semantic error in the QoS operation", [84] = "Syntactical error in the QoS operation",
            [85] = "Invalid mapped EPS bearer identity", [95] = "Semantically incorrect message",
            [96] = "Invalid mandatory information", [97] = "Message type non-existent or not implemented",
            [98] = "Message type not compatible with the protocol state",
            [99] = "Information element non-existent or not implemented", [100] = "Conditional IE error",
            [101] = "Message not compatible with the protocol state", [111] = "Protocol error, unspecified"
        };
        fprintf(fp, ",\"cause_code\":%u", s->cause);
        if (s->cause < sizeof(labels)/sizeof(*labels) && labels[s->cause]) {
            fputs(",\"cause_text\":", fp);
            sig_json_escape_str(fp, labels[s->cause]);
        }
    }
    if (s->qi_count) {
        fputs(",\"five_qi\":[", fp);
        for (size_t i = 0; i < s->qi_count; i++) fprintf(fp, "%s%u", i ? "," : "", s->five_qi[i]);
        fputc(']', fp);
    }
    if (s->dnn[0]) { fputs(",\"dnn\":", fp); sig_json_escape_str(fp, s->dnn); }
}

static bool sig_sm_body(const uint8_t *b, size_t n, SigSession *s) {
    if (n < 4 || b[0] != 0x2e) return false;
    uint8_t mt = b[3];
    const char *allowed = sig_optional_ies(mt);
    if (!allowed) return false;
    s->psi = b[1]; s->pti = b[2]; b += 4; n -= 4;
    switch (mt) {
    case 0xc1: /* Integrity protection maximum data rate */
        if (n < 2) return false;
        b += 2; n -= 2; break;
    case 0xc2: { /* SSC mode/session type, QoS rules (LV-E), Session-AMBR (LV) */
        if (n < 3) return false;
        size_t rules = sig_be16(b + 1);
        b += 3; n -= 3;
        if (rules < 4 || rules > n) return false;
        n -= rules;
        while (rules) {
            if (rules < 4) return false;
            size_t body = sig_be16(b + 1);
            if (!body || body > rules - 3) return false;
            b += 3 + body; rules -= 3 + body;
        }
        if (n < 7 || b[0] != 6) return false;
        b += 7; n -= 7; break;
    }
    case 0xc5: case 0xc6: { /* EAP message (LV-E) */
        if (n < 2) return false;
        size_t len = sig_be16(b);
        if (len < 4 || len > n - 2) return false;
        b += 2 + len; n -= 2 + len; break;
    }
    case 0xc3: case 0xca: case 0xcd: case 0xd2: case 0xd3: case 0xd6:
        if (!n) return false;
        s->cause = *b++; s->has_cause = true; n--; break;
    }
    return sig_ies(b, n, allowed, false, s);
}

static void sig_session(const uint8_t *b, size_t n, SigSession *out) {
    SigSession s = {0};
    if (n >= 2 && b[0] == 0x7e && (b[1] == 1 || b[1] == 3)) {
        if (n < 7) return;
        b += 7; n -= 7; /* Integrity-only header, MAC and sequence number */
    }
    if (n && b[0] == 0x7e) {
        if (n < 6 || b[1] != 0 || (b[2] != 0x67 && b[2] != 0x68) || b[3] != 1) return;
        const char *allowed = b[2] == 0x67 ? "\x12\x59\x80\x22\x25\x24\xa0\xf0" : "\x12\x24\x58\x37\x3a";
        size_t len = sig_be16(b + 4);
        b += 6; n -= 6;
        if (len > n || !sig_sm_body(b, len, &s) || !sig_ies(b + len, n - len, allowed, true, &s)) return;
    } else if (!sig_sm_body(b, n, &s)) return;
    s.valid = true;
    *out = s;
}

static void sig_parse_nas(const SigSource *src, const uint8_t *raw, size_t raw_len, SigParsed *p) {
    p->rat = src->rat;
    p->layer = "NAS";
    p->direction = src->direction;
    p->channel = src->layer;
    p->name = src->layer;
    p->payload = raw;
    p->payload_len = raw_len;
    p->segment_id = -1;
    if (raw_len < 16) return;
    const uint8_t *b = raw + 12;
    size_t blen = raw_len - 12;
    size_t off = strcmp(src->rat, "NR") == 0 ? 7 : 4;
    if (blen < off) return;
    p->version = strcmp(src->rat, "NR") == 0 ? get_le32(b) : b[0];
    p->payload = b + off;
    p->payload_len = blen - off;
    if (strcmp(src->rat, "NR") == 0) sig_session(p->payload, p->payload_len, &p->session);
    if (strcmp(src->layer, "5GSM") == 0) {
        if (p->payload_len < 4 || p->payload[0] != 0x2e) return;
        uint8_t mt = p->payload[3];
        p->pdu_id = mt;
        switch (mt) {
            case 0xc1: p->name = "PDU session establishment request"; break;
            case 0xc2: p->name = "PDU session establishment accept"; break;
            case 0xc3: p->name = "PDU session establishment reject"; break;
            case 0xc5: p->name = "PDU session authentication command"; break;
            case 0xc6: p->name = "PDU session authentication complete"; break;
            case 0xc7: p->name = "PDU session authentication result"; break;
            case 0xc9: p->name = "PDU session modification request"; break;
            case 0xca: p->name = "PDU session modification reject"; break;
            case 0xcb: p->name = "PDU session modification command"; break;
            case 0xcc: p->name = "PDU session modification complete"; break;
            case 0xcd: p->name = "PDU session modification command reject"; break;
            case 0xd1: p->name = "PDU session release request"; break;
            case 0xd2: p->name = "PDU session release reject"; break;
            case 0xd3: p->name = "PDU session release command"; break;
            case 0xd4: p->name = "PDU session release complete"; break;
            case 0xd6: p->name = "5GSM status"; break;
            default: p->name = "5GSM message"; break;
        }
        if (strcmp(p->direction, "unknown") == 0) {
            const char *direction = sig_5gsm_direction(mt);
            if (direction) p->direction = direction;
        }
        return;
    }
    if (strcmp(src->layer, "5GMM") == 0) {
        if (p->payload_len < 2 || p->payload[0] != 0x7e) return;
        uint8_t sht = p->payload[1] & 0x0f;
        const uint8_t *inner = p->payload;
        size_t inner_len = p->payload_len;
        if (sht == 1 || sht == 3) {
            if (p->payload_len >= 10 && p->payload[7] == 0x7e && (p->payload[8] & 0x0f) == 0) {
                inner = p->payload + 7;
                inner_len = p->payload_len - 7;
            } else {
                p->name = "Security protected 5GS NAS message";
                return;
            }
        } else if (sht != 0) {
            p->name = "Security protected 5GS NAS message";
            return;
        }
        if (inner_len < 3) return;
        uint8_t mt = inner[2];
        p->pdu_id = mt;
        switch (mt) {
            case 0x41: p->name = "Registration request"; break;
            case 0x42: p->name = "Registration accept"; break;
            case 0x43: p->name = "Registration complete"; break;
            case 0x44: p->name = "Registration reject"; break;
            case 0x45: p->name = "Deregistration request from UE"; break;
            case 0x46: p->name = "Deregistration accept to UE"; break;
            case 0x47: p->name = "Deregistration request to UE"; break;
            case 0x48: p->name = "Deregistration accept from UE"; break;
            case 0x4c: p->name = "Service request"; break;
            case 0x4d: p->name = "Service reject"; break;
            case 0x4e: p->name = "Service accept"; break;
            case 0x4f: p->name = "Control plane service request"; break;
            case 0x54: p->name = "Configuration update command"; break;
            case 0x55: p->name = "Configuration update complete"; break;
            case 0x56: p->name = "Authentication request"; break;
            case 0x57: p->name = "Authentication response"; break;
            case 0x58: p->name = "Authentication reject"; break;
            case 0x59: p->name = "Authentication failure"; break;
            case 0x5a: p->name = "Authentication result"; break;
            case 0x5b: p->name = "Identity request"; break;
            case 0x5c: p->name = "Identity response"; break;
            case 0x5d: p->name = "Security mode command"; break;
            case 0x5e: p->name = "Security mode complete"; break;
            case 0x5f: p->name = "Security mode reject"; break;
            case 0x64: p->name = "5GMM status"; break;
            case 0x65: p->name = "Notification"; break;
            case 0x66: p->name = "Notification response"; break;
            case 0x67: p->name = "UL NAS transport"; break;
            case 0x68: p->name = "DL NAS transport"; break;
            case 0x69: p->name = "Network slice-specific authentication command"; break;
            case 0x6a: p->name = "Network slice-specific authentication complete"; break;
            case 0x6b: p->name = "Network slice-specific authentication result"; break;
            default: p->name = "5GMM message"; break;
        }
    } else if (strcmp(src->layer, "EMM") == 0) {
        if (p->payload_len < 1 || (p->payload[0] & 0x0f) != 7) return;
        uint8_t sht = p->payload[0] >> 4;
        if (sht == 12) {
            if (p->payload_len >= 4) p->name = "Service request";
            return;
        }
        const uint8_t *inner = p->payload;
        size_t inner_len = p->payload_len;
        if (sht == 1 || sht == 3) {
            if (p->payload_len >= 8 && (p->payload[6] & 0x0f) == 7 && (p->payload[6] >> 4) == 0) {
                inner = p->payload + 6;
                inner_len = p->payload_len - 6;
            } else {
                p->name = "Security protected EMM NAS message";
                return;
            }
        } else if (sht != 0) {
            p->name = "Security protected EMM NAS message";
            return;
        }
        if (inner_len < 2) return;
        p->pdu_id = inner[1];
        switch (p->pdu_id) {
            case 0x41: p->name = "Attach request"; break;
            case 0x42: p->name = "Attach accept"; break;
            case 0x43: p->name = "Attach complete"; break;
            case 0x44: p->name = "Attach reject"; break;
            case 0x45: p->name = "Detach request"; break;
            case 0x46: p->name = "Detach accept"; break;
            case 0x48: p->name = "Tracking area update request"; break;
            case 0x49: p->name = "Tracking area update accept"; break;
            case 0x4a: p->name = "Tracking area update complete"; break;
            case 0x4b: p->name = "Tracking area update reject"; break;
            case 0x4c: p->name = "Extended service request"; break;
            case 0x4e: p->name = "Service reject"; break;
            case 0x50: p->name = "GUTI reallocation command"; break;
            case 0x51: p->name = "GUTI reallocation complete"; break;
            case 0x52: p->name = "Authentication request"; break;
            case 0x53: p->name = "Authentication response"; break;
            case 0x54: p->name = "Authentication reject"; break;
            case 0x55: p->name = "Identity request"; break;
            case 0x56: p->name = "Identity response"; break;
            case 0x5c: p->name = "Authentication failure"; break;
            case 0x5d: p->name = "Security mode command"; break;
            case 0x5e: p->name = "Security mode complete"; break;
            case 0x5f: p->name = "Security mode reject"; break;
            case 0x60: p->name = "EMM status"; break;
            case 0x61: p->name = "EMM information"; break;
            case 0x62: p->name = "Downlink NAS transport"; break;
            case 0x63: p->name = "Uplink NAS transport"; break;
            case 0x64: p->name = "CS service notification"; break;
            default: p->name = "EMM message"; break;
        }
    } else {
        if (p->payload_len < 3 || (p->payload[0] & 0x0f) != 2) return;
        p->pdu_id = p->payload[2];
        switch (p->pdu_id) {
            case 0xc1: p->name = "Activate default EPS bearer context request"; break;
            case 0xc2: p->name = "Activate default EPS bearer context accept"; break;
            case 0xc3: p->name = "Activate default EPS bearer context reject"; break;
            case 0xc5: p->name = "Activate dedicated EPS bearer context request"; break;
            case 0xc6: p->name = "Activate dedicated EPS bearer context accept"; break;
            case 0xc7: p->name = "Activate dedicated EPS bearer context reject"; break;
            case 0xc9: p->name = "Modify EPS bearer context request"; break;
            case 0xca: p->name = "Modify EPS bearer context accept"; break;
            case 0xcb: p->name = "Modify EPS bearer context reject"; break;
            case 0xcd: p->name = "Deactivate EPS bearer context request"; break;
            case 0xce: p->name = "Deactivate EPS bearer context accept"; break;
            case 0xd0: p->name = "PDN connectivity request"; break;
            case 0xd1: p->name = "PDN connectivity reject"; break;
            case 0xd2: p->name = "PDN disconnect request"; break;
            case 0xd3: p->name = "PDN disconnect reject"; break;
            case 0xd4: p->name = "Bearer resource allocation request"; break;
            case 0xd5: p->name = "Bearer resource allocation reject"; break;
            case 0xd6: p->name = "Bearer resource modification request"; break;
            case 0xd7: p->name = "Bearer resource modification reject"; break;
            case 0xd9: p->name = "ESM information request"; break;
            case 0xda: p->name = "ESM information response"; break;
            case 0xe8: p->name = "ESM status"; break;
            default: p->name = "ESM message"; break;
        }
    }
}

/* Optional diagnostics. Single producer until join; serialize only at the
 * final status write. No payloads, allocation or file I/O in the poll loop. */
#define SIG_SLOW_GAP_US 5000u
#define SIG_TRACE_CAP 128u
#define SIG_TRACE_STEPS 8u
typedef struct {
    uint64_t start, end;
    uint16_t id;
    uint8_t type;
    int result;
} SigTraceStep;
typedef struct {
    uint64_t from, gap, query_us, wait_us;
    unsigned count;
    bool warm;
    SigTraceStep steps[SIG_TRACE_STEPS];
} SigTraceGap;
typedef struct {
    SigTraceGap current, gaps[SIG_TRACE_CAP];
    unsigned slow, used, paired_wakes;
} SigTrace;

static void sig_trace_read(SigTrace *tr, uint16_t id, uint8_t type, int result,
                           uint64_t start, uint64_t end, bool warm) {
    SigTraceGap *g = &tr->current;
    if (g->from) {
        g->query_us += end - start;
        g->warm |= warm;
        if (g->count < SIG_TRACE_STEPS)
            g->steps[g->count] = (SigTraceStep){start, end, id, type, result};
        g->count++;
    }
    if (type || result < 0) return;
    if (g->from && end - g->from >= SIG_SLOW_GAP_US) {
        g->gap = end - g->from;
        tr->slow++;
        /* Bound memory, retaining the longest gaps even under overload. */
        if (tr->used < SIG_TRACE_CAP) tr->gaps[tr->used++] = *g;
        else {
            unsigned min = 0;
            for (unsigned i = 1; i < tr->used; i++)
                if (tr->gaps[i].gap < tr->gaps[min].gap) min = i;
            if (g->gap > tr->gaps[min].gap) tr->gaps[min] = *g;
        }
    }
    g->from = end;
    g->wait_us = g->query_us = g->count = 0;
    g->warm = false;
}

static void sig_trace_json(FILE *fp, const SigTrace *tr) {
    fprintf(fp, ",\"slow_gap_threshold_us\":%u,\"slow_gap_count\":%u,\"ambr_wakes\":%u,\"slow_gaps\":[",
            SIG_SLOW_GAP_US, tr->slow, tr->paired_wakes);
    for (unsigned i = 0; i < tr->used; i++) {
        const SigTraceGap *g = &tr->gaps[i];
        fprintf(fp, "%s{\"from_us\":%llu,\"gap_us\":%llu,\"query_us\":%llu,\"wait_us\":%llu,"
                    "\"warm\":%s,\"count\":%u,\"steps\":[", i ? "," : "",
                (unsigned long long)g->from, (unsigned long long)g->gap,
                (unsigned long long)g->query_us, (unsigned long long)g->wait_us,
                g->warm ? "true" : "false", g->count);
        for (unsigned j = 0; j < g->count && j < SIG_TRACE_STEPS; j++) {
            const SigTraceStep *s = &g->steps[j];
            fprintf(fp, "%s{\"id\":\"%04X\",\"type\":%u,\"offset_us\":%llu,\"duration_us\":%llu,\"result\":%d}",
                    j ? "," : "", s->id, s->type, (unsigned long long)(s->start - g->from),
                    (unsigned long long)(s->end - s->start), s->result);
        }
        fputs("]}", fp);
    }
    fputc(']', fp);
}

/* One polling producer, one status writer. Never sort on the QRTR path.
 * Totals/maxima are cumulative; quantiles use the latest 1024 observations. */
#define SIG_TIME_WINDOW 1024u
enum SigTimeKind { T_POLL, T_GLOBAL, T_DEDICATED, T_GAP, T_BURST, T_IDLE, T_KINDS };
static const char *const sig_time_names[T_KINDS] = {
    "poll", "global_query", "dedicated_query", "global_gap", "burst_gap", "idle_gap"
};
typedef struct {
    atomic_uint samples[SIG_TIME_WINDOW];
    atomic_uint count, max_us, errors, empty;
} SigTiming;
static const uint16_t sig_metric_ids[] = {
    0xB821, 0xB80A, 0xB80B, 0xB800, 0xB801, 0xB0C0, 0xB0EC, 0xB0ED, 0xB0E2, 0xB0E3
};
#define SIG_METRIC_IDS (sizeof(sig_metric_ids) / sizeof(sig_metric_ids[0]))
typedef struct {
    unsigned zlog, matched, missed, dci, aux;
    /* Match window: DIAG reception minus zlog reception, -100 .. +600 ms. */
    unsigned delays[701];
} SigIdStats;
typedef struct {
    SigTiming times[T_KINDS];
    uint64_t last_global_us;
    bool waited;
    SigIdStats ids[SIG_METRIC_IDS], total;
    unsigned batch_max;
    uint32_t scratch[SIG_TIME_WINDOW];
} SigMetrics;

static uint64_t sig_mono_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000u;
}

static void sig_sample(SigTiming *t, uint64_t us) {
    unsigned n = atomic_load_explicit(&t->count, memory_order_relaxed);
    unsigned v = us > UINT32_MAX ? UINT32_MAX : (unsigned)us;
    atomic_store_explicit(&t->samples[n % SIG_TIME_WINDOW], v, memory_order_relaxed);
    if (v > atomic_load_explicit(&t->max_us, memory_order_relaxed))
        atomic_store_explicit(&t->max_us, v, memory_order_relaxed);
    atomic_store_explicit(&t->count, n + 1, memory_order_release);
}

static void sig_measure_query(SigMetrics *m, uint8_t type, int result, uint64_t start, uint64_t end) {
    SigTiming *t = &m->times[type ? T_DEDICATED : T_GLOBAL];
    sig_sample(t, end - start);
    if (result < 0) { atomic_fetch_add(&t->errors, 1); return; }
    if (!result) atomic_fetch_add(&t->empty, 1);
    if (type) return;
    /* Completion to completion, including unchanged/empty slots. A failed
     * read doesn't break the gap; dedicated queries and waits are included. */
    if (m->last_global_us) {
        uint64_t delta = end - m->last_global_us;
        sig_sample(&m->times[T_GAP], delta);
        sig_sample(&m->times[m->waited ? T_IDLE : T_BURST], delta);
    }
    m->last_global_us = end;
    m->waited = false;
}

static SigIdStats *sig_id_stats(SigMetrics *m, uint16_t id) {
    if (m) for (size_t i = 0; i < SIG_METRIC_IDS; i++)
        if (sig_metric_ids[i] == id) return &m->ids[i];
    return NULL;
}

#ifdef SIG_ENABLE_DIAG_AUX
static void sig_note_match(SigMetrics *m, uint16_t id, uint64_t diag_ms, uint64_t zlog_ms) {
    SigIdStats *s = sig_id_stats(m, id);
    int64_t bin = (int64_t)diag_ms - (int64_t)zlog_ms + 100;
    if (!s || bin < 0 || bin > 700) return;
    s->delays[bin]++; s->matched++;
    m->total.delays[bin]++; m->total.matched++;
}
#endif

static void sig_delay_json(FILE *fp, const SigIdStats *s) {
    if (!s->matched) return;
    unsigned sum = 0;
    int p50 = -101, p99 = -101;
    for (int i = 0; i <= 700; i++) {
        sum += s->delays[i];
        if (p50 == -101 && sum * 100ULL >= s->matched * 50ULL) p50 = i - 100;
        if (sum * 100ULL >= s->matched * 99ULL) { p99 = i - 100; break; }
    }
    fprintf(fp, ",\"diag_delay_p50_ms\":%d,\"diag_delay_p99_ms\":%d", p50, p99);
}

static int sig_cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a, vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

static void sig_metrics_json(FILE *fp, SigMetrics *m) {
    if (!m) { fputs(",\"poll_p99_us\":0,\"poll_max_us\":0", fp); return; }
    for (unsigned i = 0; i < T_KINDS; i++) {
        const SigTiming *t = &m->times[i];
        const char *k = sig_time_names[i];
        unsigned count = atomic_load_explicit(&t->count, memory_order_acquire);
        unsigned n = count < SIG_TIME_WINDOW ? count : SIG_TIME_WINDOW;
        for (unsigned j = 0; j < n; j++)
            m->scratch[j] = atomic_load_explicit(&t->samples[j], memory_order_relaxed);
        qsort(m->scratch, n, sizeof(m->scratch[0]), sig_cmp_u32);
        fprintf(fp, ",\"%s_samples\":%u,\"%s_p50_us\":%u,\"%s_p99_us\":%u,\"%s_max_us\":%u",
                k, count, k, n ? m->scratch[n / 2] : 0,
                k, n ? m->scratch[n * 99 / 100] : 0, k, atomic_load(&t->max_us));
        if (i == T_GLOBAL || i == T_DEDICATED)
            fprintf(fp, ",\"%s_errors\":%u,\"%s_empty\":%u", k, atomic_load(&t->errors), k, atomic_load(&t->empty));
    }
    fprintf(fp, ",\"diag_batch_max\":%u", m->batch_max);
    sig_delay_json(fp, &m->total);
    fputs(",\"by_log_id\":{", fp);
    bool comma = false;
    for (size_t i = 0; i < SIG_METRIC_IDS; i++) {
        const SigIdStats *s = &m->ids[i];
        if (!s->zlog && !s->matched && !s->missed && !s->dci && !s->aux) continue;
        fprintf(fp, "%s\"%04X\":{\"zlog_records\":%u,\"diag_observed\":%u,\"zlog_matched\":%u,"
                    "\"zlog_missed\":%u,\"dci_records\":%u,\"aux_records\":%u",
                comma ? "," : "", sig_metric_ids[i], s->zlog, s->matched + s->missed,
                s->matched, s->missed, s->dci, s->aux);
        sig_delay_json(fp, s);
        fputc('}', fp);
        comma = true;
    }
    fputc('}', fp);
}

#ifndef SIG_BYTE_LIMIT
#define SIG_BYTE_LIMIT (8ULL * 1024 * 1024)
#endif
typedef struct {
    char id[65];
    const char *capture_mode;
    const char *profile;
    unsigned idle_us;
    bool sequential;
    SigTrace *trace;
    atomic_uint prewarm_count;
    atomic_bool prewarm_active;
    bool ready, failed;
    unsigned long long output_bytes;
    unsigned count, max_records, diag_observed, diag_queue_dropped;
    unsigned diag_callbacks, diag_valid_frames, diag_pending, diag_ambiguous;
    unsigned b821_pairs, b821_200, nonpcch_pairs, nonpcch_200, b821_back, zlog_back;
    uint64_t prev_z_ts, prev_rrc_ts, prev_rrc_us;
    bool prev_nonpcch;
    atomic_bool sched_published;
    int set_rc, get_rc, policy, priority;
    bool diag_enabled, diag_shutdown_timeout;
    bool diag_mask_raw_sent, diag_mask_hdlc_sent;
    int diag_mask_raw_rc, diag_mask_hdlc_rc;
    unsigned diag_mask_acks, diag_mask_rejected;
    bool dci_enabled;
    unsigned dci_records, ring_dropped, zlog_matched, zlog_missed;
    SigMetrics *metrics;
    atomic_uint zlog_rearms;
} SigCapture;

/* A fresh, private inode for every publication. Never open or truncate the
 * existing path: readers holding the previous capture can finish safely. */
static FILE *sig_new_file(const char *path, char tmp[PATH_MAX]) {
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1) return NULL;
    } else if (errno != ENOENT) return NULL;
    if (snprintf(tmp, PATH_MAX, "%s.XXXXXX", path) >= PATH_MAX) return NULL;
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, "w");
    if (!fp) { close(fd); unlink(tmp); }
    return fp;
}

enum SigWriteResult { SIG_WRITE_OK, SIG_WRITE_BYTE_LIMIT, SIG_WRITE_RECORD_LIMIT, SIG_WRITE_ERROR };

/* The capture thread owns the output fd and all sequence/limit accounting. */
static enum SigWriteResult sig_write_record(SigCapture *cap, FILE *out, const char *line, size_t len) {
    if (cap->count >= cap->max_records) return SIG_WRITE_RECORD_LIMIT;
    if (len > SIG_BYTE_LIMIT - cap->output_bytes) return SIG_WRITE_BYTE_LIMIT;
    ssize_t written;
    do { written = write(fileno(out), line, len); } while (written < 0 && errno == EINTR);
    if (written != (ssize_t)len) {
        if (written > 0) {
            int rc = ftruncate(fileno(out), (off_t)cap->output_bytes);
            if (rc) perror("rollback partial signaling record");
        }
        return SIG_WRITE_ERROR;
    }
    cap->output_bytes += len;
    cap->count++;
    return SIG_WRITE_OK;
}

static bool sig_write_can_continue(SigCapture *cap, enum SigWriteResult status,
                                   const char **reason, unsigned *errors) {
    if (status == SIG_WRITE_OK && cap->count >= cap->max_records) status = SIG_WRITE_RECORD_LIMIT;
    switch (status) {
        case SIG_WRITE_OK: return true;
        case SIG_WRITE_BYTE_LIMIT: *reason = "byte_limit"; break;
        case SIG_WRITE_RECORD_LIMIT: *reason = "record_limit"; break;
        case SIG_WRITE_ERROR:
            *reason = "output_write_failed";
            (*errors)++;
            cap->failed = true;
            break;
    }
    return false;
}

/* Only one writer. Acquire/release protects the once-only scheduler snapshot. */
static void sig_check_scheduler(SigCapture *cap, bool requested) {
    struct sched_param sp = {.sched_priority = 10};
    cap->set_rc = requested ? pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) : -1;
    cap->get_rc = pthread_getschedparam(pthread_self(), &cap->policy, &sp);
    cap->priority = cap->get_rc ? -1 : sp.sched_priority;
    atomic_store_explicit(&cap->sched_published, true, memory_order_release);
}

static void sig_clock_status(FILE *fp, const SigCapture *cap) {
    if (atomic_load_explicit(&cap->sched_published, memory_order_acquire)) {
        const char *policy = cap->get_rc ? "unknown" : cap->policy == SCHED_FIFO ? "SCHED_FIFO" :
            cap->policy == SCHED_RR ? "SCHED_RR" : cap->policy == SCHED_OTHER ? "SCHED_OTHER" : "other";
        fprintf(fp, ",\"scheduler_requested\":\"%s\",\"scheduler_requested_priority\":%d,"
                    "\"scheduler_effective\":\"%s\",\"scheduler_priority\":%d,"
                    "\"scheduler_set_rc\":%d,\"scheduler_get_rc\":%d",
                cap->set_rc < 0 ? "none" : "SCHED_FIFO", cap->set_rc < 0 ? 0 : 10,
                policy, cap->priority, cap->set_rc, cap->get_rc);
    }
    fprintf(fp, ",\"b821_pairs\":%u,\"b821_cadence_200ms\":%u,\"b821_non_pcch_pairs\":%u,"
                "\"b821_non_pcch_cadence_200ms\":%u,\"b821_qxdm_backsteps\":%u,\"zlog_qxdm_backsteps\":%u",
            cap->b821_pairs, cap->b821_200, cap->nonpcch_pairs, cap->nonpcch_200, cap->b821_back, cap->zlog_back);
}

static bool sig_write_status(const SigCapture *cap, const char *path, bool running, time_t started, int duration,
                             unsigned count, unsigned fragments, unsigned errors,
                             unsigned truncated_errors,
                             unsigned long long raw_bytes, const char *reason) {
    char tmp[PATH_MAX];
    FILE *fp = sig_new_file(path, tmp);
    if (!fp) return false;
    time_t now = time(NULL);
    long elapsed = started > 0 ? (long)(now - started) : 0;
    if (elapsed < 0) elapsed = 0;
    long remaining = duration > 0 ? (long)duration - elapsed : 0;
    if (remaining < 0) remaining = 0;
    fprintf(fp, "{\"capture_id\":\"%s\",\"capture_mode\":", cap->id);
    sig_json_escape_str(fp, cap->capture_mode ? cap->capture_mode : "all");
    fprintf(fp, ",\"interleave\":%s", cap->sequential ? "false" : "true");
    if (!running && cap->trace) sig_trace_json(fp, cap->trace);
    fprintf(fp, ",\"capture_profile\":\"%s\",\"idle_wait_us\":%u,\"prewarm_count\":%u,\"prewarm_active\":%s",
            cap->profile ? cap->profile : "eco", cap->profile ? cap->idle_us : 1500u,
            atomic_load(&cap->prewarm_count), running && atomic_load(&cap->prewarm_active) ? "true" : "false");
    fprintf(fp, ",\"capture_ready\":%s,\"output_bytes\":%llu,",
            cap->ready && running ? "true" : "false", cap->output_bytes);
    fprintf(fp, "\"ok\":%s,\"running\":%s,\"pid\":%d,\"started_ts\":%lld,"
                "\"updated_ts\":%lld,\"duration_sec\":%d,\"remaining_sec\":%ld,"
                "\"count\":%u,\"fragments\":%u,\"errors\":%u,\"truncated_errors\":%u,\"raw_bytes\":%llu,\"reason\":",
            cap->failed ? "false" : "true", running ? "true" : "false", (int)getpid(), (long long)started, (long long)now,
            duration, remaining, count, fragments, errors, truncated_errors, raw_bytes);
    sig_json_escape_str(fp, reason ? reason : "");
    fprintf(fp, ",\"dci_enabled\":%s,\"dci_records\":%u,\"ring_dropped\":%u,"
                "\"zlog_matched\":%u,\"zlog_missed\":%u",
            cap->dci_enabled ? "true" : "false", cap->dci_records, cap->ring_dropped,
            cap->zlog_matched, cap->zlog_missed);
    sig_metrics_json(fp, cap->metrics);
    sig_clock_status(fp, cap);
#ifdef SIG_ENABLE_DIAG_AUX
    fprintf(fp, ",\"diag_observed\":%u,\"diag_queue_dropped\":%u,\"diag_callbacks\":%u,\"diag_valid_frames\":%u,"
                "\"diag_pending\":%u,\"diag_enabled\":%s,\"diag_shutdown_timeout\":%s",
            cap->diag_observed, cap->diag_queue_dropped, cap->diag_callbacks, cap->diag_valid_frames, cap->diag_pending,
            cap->diag_enabled ? "true" : "false", cap->diag_shutdown_timeout ? "true" : "false");
    fprintf(fp, ",\"diag_ambiguous\":%u", cap->diag_ambiguous);
    if (cap->diag_mask_raw_sent) fprintf(fp, ",\"diag_mask_raw_rc\":%d", cap->diag_mask_raw_rc);
    if (cap->diag_mask_hdlc_sent) fprintf(fp, ",\"diag_mask_hdlc_rc\":%d", cap->diag_mask_hdlc_rc);
    fprintf(fp, ",\"zlog_rearms\":%u", atomic_load(&cap->zlog_rearms));
    fprintf(fp, ",\"diag_mask_acks\":%u,\"diag_mask_rejected\":%u", cap->diag_mask_acks, cap->diag_mask_rejected);
#endif
    fprintf(fp, "}\n");
    bool ok = !ferror(fp);
    if (fclose(fp) != 0 || !ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool sig_trunc_prefix_ok(const uint8_t *resp, uint32_t stored_len) {
    if (stored_len <= SIG_ZLOG_MAX || stored_len > 1022) return false;
    /* When stored_len <= 1020, resp[0x404..0x405] holds the QMI result status;
     * when stored_len is 1021..1022, MPSS zte_srv writes payload bytes into 0x404..0x405. */
    if (stored_len <= 0x404 - 8 && (resp[0x404] || resp[0x405])) return false;
    const uint8_t *raw = resp + 8;
    uint16_t rec_len = sig_le16(raw);
    uint16_t log_id = sig_le16(raw + 2);
    if (rec_len < stored_len) return false;
    const uint8_t *b = raw + 12;
    size_t blen = SIG_ZLOG_MAX - 12;
    if (log_id == 0xB821) {
        uint32_t ver = get_le32(b);
        size_t off = 0, len_off = (ver >= 0x11) ? 29 : ((ver == 0x0c || ver == 0x0e) ? 21 : 20);
        if (ver == 0x09) off = 24;
        else if (ver == 0x0c || ver == 0x0e) off = 23;
        else if (ver == 0x11) off = 31;
        else if (ver == 0x13 || ver == 0x14 || ver == 0x19) off = 32;
        else if (ver == 0x17 || ver == 0x18 || ver == 0x1a || ver == 0x1c) off = 35;
        else return false;
        uint16_t decl = sig_le16(b + len_off);
        return blen >= off && decl > 0 && (size_t)decl + 12u + off <= (size_t)rec_len;
    }
    if (log_id == 0xB0C0) {
        uint8_t ver = b[0];
        if (ver == 0 || ver > 64) return false;
        size_t off = (ver >= 30) ? 24 : (ver >= 25) ? 21 : (ver >= 8) ? 19 : (ver >= 5) ? 17 : 13;
        size_t len_off = (ver >= 25) ? 19 : (ver >= 8) ? 17 : (ver >= 5) ? 15 : 11;
        uint16_t decl = sig_le16(b + len_off);
        return blen >= off && decl > 0 && (size_t)decl + 12u + off <= (size_t)rec_len;
    }
    return false;
}

static int sig_fetch_zlog(qmi_client_type cli, qmi_client_send_msg_sync_fn fn_send,
                          uint16_t log_id, uint8_t log_type, uint8_t *resp) {
    uint8_t req[0x408];
    memset(req, 0, sizeof(req));
    memset(resp, 0, 0x40c);
    uint32_t subcmd = 0x13, buflen = 0x400;
    memcpy(req + 0, &subcmd, 4);
    memcpy(req + 4, &buflen, 4);
    memcpy(req + 8, &log_id, 2);
    req[10] = log_type;
    int rc = fn_send(cli, 0x000D, req, sizeof(req), resp, 0x40c, 1000);
    if (!rc) {
        uint32_t stored_len = get_le32(resp + 4);
        if (stored_len > SIG_ZLOG_MAX && sig_trunc_prefix_ok(resp, stored_len))
            return SIG_ZLOG_MAX;
        if (stored_len > 0x404 - 8 && stored_len <= 1022 && sig_le16(resp + 10) == 0xb821 &&
            sig_le16(resp + 8) >= stored_len && (get_le32(resp + 12) || get_le32(resp + 16)))
            return -2;
    }
    int n = zte_response_len(rc, resp, 0x40c);
    if (n > SIG_ZLOG_MAX && sig_le16(resp + 10) == 0xb821 &&
        sig_le16(resp + 8) >= (unsigned)n && (get_le32(resp + 12) || get_le32(resp + 16)))
        return -2; /* Structurally identified oversized B821 reply, not a generic error. */
    return (n > SIG_ZLOG_MAX || (n > 0 && n < 12)) ? -1 : n;
}

static SigSource *sig_actual_source(SigSource *sources, size_t nsrc, uint16_t log_id, uint8_t log_type) {
    uint8_t effective_type = (log_id == 0xB800 || log_id == 0xB0E2) ? log_type : 0;
    for (size_t i = 0; i < nsrc; i++) {
        if (sources[i].log_id == log_id && sources[i].log_type == effective_type)
            return &sources[i];
    }
    return NULL;
}

static void sig_prime_source(SigSource *src, const uint8_t *raw, size_t raw_len) {
    if (!src || !raw || raw_len == 0 || raw_len > SIG_ZLOG_MAX) return;
    memcpy(src->last_data, raw, raw_len);
    src->last_len = raw_len;
}

static bool sig_dedup_seen_cap(SigDedupEntry *ring, size_t capacity, size_t *ring_pos,
                               uint16_t log_id, uint64_t qxdm_ts, const uint8_t *raw, size_t rlen) {
    uint32_t fnv = sig_fnv1a32(raw, rlen);
    for (size_t i = 0; i < capacity; i++) {
        if (ring[i].log_id == log_id && ring[i].rlen == (uint16_t)rlen &&
            ring[i].qxdm_ts == qxdm_ts && ring[i].fnv32 == fnv)
            return true;
    }
    ring[*ring_pos].log_id = log_id;
    ring[*ring_pos].rlen = (uint16_t)rlen;
    ring[*ring_pos].qxdm_ts = qxdm_ts;
    ring[*ring_pos].fnv32 = fnv;
    *ring_pos = (*ring_pos + 1) % capacity;
    return false;
}

static bool sig_dedup_seen(SigDedupEntry *ring, size_t *ring_pos,
                           uint16_t log_id, uint64_t qxdm_ts, const uint8_t *raw, size_t rlen) {
    return sig_dedup_seen_cap(ring, SIG_DEDUP_RING, ring_pos, log_id, qxdm_ts, raw, rlen);
}

/* Timed waits must use the clock actually selected for this condition. */
static bool sig_cond_init(pthread_cond_t *cond, clockid_t *clock_id) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        bool ok = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
                  pthread_cond_init(cond, &attr) == 0;
        pthread_condattr_destroy(&attr);
        if (ok) {
            *clock_id = CLOCK_MONOTONIC;
            return true;
        }
    }
    *clock_id = CLOCK_REALTIME;
    return pthread_cond_init(cond, NULL) == 0;
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool cond_inited;
    clockid_t cond_clock;
    bool pending_wake;
    bool prefer_ambr;
} SigWakeState;

static void sig_wake_init(SigWakeState *w) {
    memset(w, 0, sizeof(*w));
    pthread_mutex_init(&w->lock, NULL);
    w->cond_inited = sig_cond_init(&w->cond, &w->cond_clock);
}

static void sig_wake_destroy(SigWakeState *w) {
    if (w->cond_inited) pthread_cond_destroy(&w->cond);
    pthread_mutex_destroy(&w->lock);
}

static void sig_wake_signal(SigWakeState *w, bool prefer_ambr) {
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    w->pending_wake = true;
    if (prefer_ambr) w->prefer_ambr = true;
    if (w->cond_inited) pthread_cond_signal(&w->cond);
    pthread_mutex_unlock(&w->lock);
}

static bool sig_wake_wait_us(SigWakeState *w, unsigned usec, bool *prefer_ambr_out) {
    if (!w) { usleep(usec); return false; }
    pthread_mutex_lock(&w->lock);
    if (!w->pending_wake && usec && !w->cond_inited) {
        pthread_mutex_unlock(&w->lock);
        usleep(usec);
        pthread_mutex_lock(&w->lock);
    } else if (!w->pending_wake && usec) {
        struct timespec ts;
        clock_gettime(w->cond_clock, &ts);
        ts.tv_sec += usec / 1000000u;
        ts.tv_nsec += (long)(usec % 1000000u) * 1000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        while (!w->pending_wake) {
            if (pthread_cond_timedwait(&w->cond, &w->lock, &ts) != 0) break;
        }
    }
    bool woken = w->pending_wake;
    w->pending_wake = false;
    if (prefer_ambr_out) *prefer_ambr_out = w->prefer_ambr;
    w->prefer_ambr = false;
    pthread_mutex_unlock(&w->lock);
    return woken;
}

static bool sig_in_burst(uint64_t now, uint64_t started, uint64_t last_fresh) {
    return now - started < 500ULL || (last_fresh && now - last_fresh < 300ULL);
}

/* Consume delayed hints BEFORE the burst poll that services them, so they
 * cannot buy another 300 ms at idle entry. Preserve any prior AMBR request.
 * A callback arriving during this poll stays pending for the next one. */
static void sig_wake_before_burst_poll(SigWakeState *w, bool *next_ambr) {
    bool ambr = false;
    if (sig_wake_wait_us(w, 0, &ambr) && ambr) *next_ambr = true;
}

#define SIG_RAW_RING_CAP 1024

enum SigRawSlotKind {
    SIG_SLOT_ZLOG_RECORD = 0,
    SIG_SLOT_TRUNC_ERR   = 1,
    SIG_SLOT_DCI_RECORD  = 2,
    SIG_SLOT_AUX_RECORD = 3,
};

typedef struct {
    uint8_t kind;
    uint8_t log_type;
    uint16_t log_id;
    uint16_t decl_len;
    uint64_t qxdm_ts;
    uint64_t recv_mono_ms;
    uint64_t recv_mono_us, wall_us;
    size_t len;
    uint8_t data[SIG_ZLOG_MAX];
    uint8_t *heap_data;
} SigRawSlot;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    bool cond_inited;
    clockid_t cond_clock;
    SigRawSlot *slots;
    size_t head;
    size_t count;
    unsigned dropped;
    bool producer_done;
    atomic_bool stop;
    atomic_bool consumer_failed;
    atomic_uint poll_errors;
    char consumer_reason[64];
    SigWakeState *wake;
} SigRawRing;

static bool sig_ring_init(SigRawRing *r, SigWakeState *wake) {
    memset(r, 0, sizeof(*r));
    r->slots = calloc(SIG_RAW_RING_CAP, sizeof(SigRawSlot));
    if (!r->slots) return false;
    pthread_mutex_init(&r->lock, NULL);
    r->cond_inited = sig_cond_init(&r->not_empty, &r->cond_clock);
    r->wake = wake;
    return true;
}

static void sig_ring_destroy(SigRawRing *r) {
    if (r->slots) {
        for (size_t i = 0; i < r->count; i++) {
            size_t idx = (r->head + i) % SIG_RAW_RING_CAP;
            free(r->slots[idx].heap_data);
            r->slots[idx].heap_data = NULL;
        }
        free(r->slots);
        r->slots = NULL;
    }
    if (r->cond_inited) pthread_cond_destroy(&r->not_empty);
    pthread_mutex_destroy(&r->lock);
}

static bool sig_ring_push_us(SigRawRing *r, uint8_t kind, uint8_t log_type, uint16_t log_id,
                          uint16_t decl_len, uint64_t qxdm_ts, uint64_t recv_mono_us,
                          uint64_t wall_us, const uint8_t *raw, size_t len) {
    if (!r || !r->slots || len > 65535u) return false;
    uint8_t *heap_buf = NULL;
    if (raw && len > SIG_ZLOG_MAX) {
        heap_buf = malloc(len);
        if (!heap_buf) {
            pthread_mutex_lock(&r->lock);
            r->dropped++;
            pthread_mutex_unlock(&r->lock);
            return false;
        }
        memcpy(heap_buf, raw, len);
    }
    pthread_mutex_lock(&r->lock);
    if (r->producer_done || atomic_load(&r->stop)) {
        pthread_mutex_unlock(&r->lock);
        free(heap_buf);
        return false;
    }
    if (r->count == SIG_RAW_RING_CAP) {
        r->dropped++;
        pthread_mutex_unlock(&r->lock);
        free(heap_buf);
        return false;
    }
    size_t tail = (r->head + r->count) % SIG_RAW_RING_CAP;
    SigRawSlot *slot = &r->slots[tail];
    memset(slot, 0, sizeof(*slot));
    slot->kind = kind;
    slot->log_type = log_type;
    slot->log_id = log_id;
    slot->decl_len = decl_len;
    slot->qxdm_ts = qxdm_ts;
    slot->recv_mono_ms = recv_mono_us / 1000;
    slot->recv_mono_us = recv_mono_us;
    slot->wall_us = wall_us;
    slot->len = len;
    if (raw && len > 0) {
        if (heap_buf) slot->heap_data = heap_buf;
        else memcpy(slot->data, raw, len);
    }
    r->count++;
    if (r->cond_inited) pthread_cond_signal(&r->not_empty);
    pthread_mutex_unlock(&r->lock);
    return true;
}

typedef struct {
    pthread_mutex_t mu;
    bool lsm_inited;
    bool started_router;
    pid_t router_pid;
    void *dh;
    int refcount;
    Diag_LSM_Init_fn pInit;
    Diag_LSM_DeInit_fn pDeInit;
    diag_register_dci_client_fn pRegDci;
    diag_get_dci_support_list_fn pListDci;
    diag_release_dci_client_fn pRelDci;
    diag_register_dci_stream_fn pRegDciStream;
    diag_log_stream_config_fn pLogStreamCfg;
    diag_register_callback_fn pRegCb;
    diag_switch_logging_fn pSwitch;
    diag_callback_send_data_fn pSendRaw;
    diag_callback_send_data_hdlc_fn pSendHdlc;
} SigDiagLsmState;

static bool sig_diag_lsm_acquire(SigDiagLsmState *lsm) {
    pthread_mutex_lock(&lsm->mu);
    if (lsm->refcount > 0 && lsm->lsm_inited) {
        lsm->refcount++;
        pthread_mutex_unlock(&lsm->mu);
        return true;
    }
    bool started_router = false;
    pid_t router = ensure_diag_router(&started_router);
    void *dh = dlopen("libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) dh = dlopen("/proc/1/root/usr/lib/libdiag.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!dh) {
        stop_diag_router_if_ours(started_router, router);
        pthread_mutex_unlock(&lsm->mu);
        return false;
    }
    lsm->pInit = (Diag_LSM_Init_fn)dlsym(dh, "Diag_LSM_Init");
    lsm->pDeInit = (Diag_LSM_DeInit_fn)dlsym(dh, "Diag_LSM_DeInit");
    lsm->pRegDci = (diag_register_dci_client_fn)dlsym(dh, "diag_register_dci_client");
    lsm->pListDci = (diag_get_dci_support_list_fn)dlsym(dh, "diag_get_dci_support_list");
    lsm->pRelDci = (diag_release_dci_client_fn)dlsym(dh, "diag_release_dci_client");
    lsm->pRegDciStream = (diag_register_dci_stream_fn)dlsym(dh, "diag_register_dci_stream");
    lsm->pLogStreamCfg = (diag_log_stream_config_fn)dlsym(dh, "diag_log_stream_config");
    lsm->pRegCb = (diag_register_callback_fn)dlsym(dh, "diag_register_callback");
    lsm->pSwitch = (diag_switch_logging_fn)dlsym(dh, "diag_switch_logging");
    lsm->pSendRaw = (diag_callback_send_data_fn)dlsym(dh, "diag_callback_send_data");
    lsm->pSendHdlc = (diag_callback_send_data_hdlc_fn)dlsym(dh, "diag_callback_send_data_hdlc");
    if (!lsm->pInit || !lsm->pDeInit || !lsm->pInit(NULL)) {
        dlclose(dh);
        stop_diag_router_if_ours(started_router, router);
        pthread_mutex_unlock(&lsm->mu);
        return false;
    }
    lsm->dh = dh;
    lsm->started_router = started_router;
    lsm->router_pid = router;
    lsm->lsm_inited = true;
    lsm->refcount = 1;
    pthread_mutex_unlock(&lsm->mu);
    return true;
}

static void sig_diag_lsm_release(SigDiagLsmState *lsm) {
    pthread_mutex_lock(&lsm->mu);
    if (lsm->refcount > 0) lsm->refcount--;
    if (lsm->refcount == 0 && lsm->lsm_inited) {
        if (lsm->pDeInit) lsm->pDeInit();
        if (lsm->dh) dlclose(lsm->dh);
        stop_diag_router_if_ours(lsm->started_router, lsm->router_pid);
        lsm->dh = NULL;
        lsm->lsm_inited = false;
        lsm->started_router = false;
        lsm->router_pid = 0;
        lsm->pInit = NULL;
        lsm->pDeInit = NULL;
        lsm->pRegDci = NULL;
        lsm->pListDci = NULL;
        lsm->pRelDci = NULL;
        lsm->pRegDciStream = NULL;
        lsm->pLogStreamCfg = NULL;
        lsm->pRegCb = NULL;
        lsm->pSwitch = NULL;
        lsm->pSendRaw = NULL;
        lsm->pSendHdlc = NULL;
    }
    pthread_mutex_unlock(&lsm->mu);
}

typedef struct {
    pthread_mutex_t dedup_lock;
    SigDedupEntry dedup[SIG_DEDUP_RING];
    size_t dedup_pos;
    atomic_bool active;
    bool want_rrc;
    bool want_nas;
    bool has_lsm_ref;
    int client_id;
    uint16_t codes[5];
    int ncodes;
    SigDiagLsmState *lsm;
    SigRawRing *ring;
} SigDciCtx;

static _Atomic(SigDciCtx *) g_sig_dci_ctx = NULL;

static void sig_dci_evt_cb(unsigned char *buf, int len) {
    (void)buf;
    (void)len;
}

static bool sig_dci_lte_id_wanted(const SigDciCtx *ctx, uint16_t log_id) {
    if (log_id == 0xB0C0) return ctx->want_rrc;
    if (log_id == 0xB0E2 || log_id == 0xB0E3 || log_id == 0xB0EC || log_id == 0xB0ED)
        return ctx->want_nas;
    return false;
}

static void sig_dci_log_cb(unsigned char *buf, int len) {
    SigDciCtx *ctx = g_sig_dci_ctx;
    if (!ctx || !atomic_load(&ctx->active) || !buf || len < 12) return;
    SigRawRing *ring = ctx->ring;
    if (!ring || atomic_load(&ring->stop) || atomic_load(&ring->consumer_failed)) return;

    const uint8_t *p = buf;
    size_t rem = (size_t)len;
    while (rem >= 12) {
        const uint8_t *raw = NULL;
        size_t adv = 0;
        uint16_t item_len = sig_le16(p);
        uint16_t log_id = sig_le16(p + 2);
        if (item_len >= 12 && item_len <= rem && sig_dci_lte_id_wanted(ctx, log_id)) {
            raw = p;
            adv = item_len;
        } else if (rem >= 16 && p[0] == 0x10) {
            uint16_t inner_len = sig_le16(p + 4);
            uint16_t inner_id = sig_le16(p + 6);
            if (inner_len >= 12 && (size_t)inner_len + 4u <= rem &&
                sig_dci_lte_id_wanted(ctx, inner_id)) {
                raw = p + 4;
                item_len = inner_len;
                log_id = inner_id;
                adv = (size_t)inner_len + 4u;
            }
        }
        if (!adv || !raw) break;

        uint64_t qts = 0;
        memcpy(&qts, raw + 4, 8);
        bool dup = false;
        pthread_mutex_lock(&ctx->dedup_lock);
        dup = sig_dedup_seen(ctx->dedup, &ctx->dedup_pos, log_id, qts, raw, item_len);
        pthread_mutex_unlock(&ctx->dedup_lock);
        if (!dup) {
            struct timespec rt;
            clock_gettime(CLOCK_REALTIME, &rt);
            uint64_t wall_us = (uint64_t)rt.tv_sec * 1000000ULL + (uint64_t)rt.tv_nsec / 1000ULL;
            sig_ring_push_us(ring, SIG_SLOT_DCI_RECORD, 0, log_id, 0, qts,
                          sig_mono_us(), wall_us, raw, item_len);
        }
        p += adv;
        rem -= adv;
    }
}

static bool sig_dci_start(SigDciCtx *ctx, SigDiagLsmState *lsm, SigRawRing *ring,
                          bool want_rrc, bool want_nas) {
    memset(ctx, 0, sizeof(*ctx));
    pthread_mutex_init(&ctx->dedup_lock, NULL);
    ctx->want_rrc = want_rrc;
    ctx->want_nas = want_nas;
    ctx->lsm = lsm;
    ctx->ring = ring;
    if (want_rrc) ctx->codes[ctx->ncodes++] = 0xB0C0;
    if (want_nas) {
        ctx->codes[ctx->ncodes++] = 0xB0E2;
        ctx->codes[ctx->ncodes++] = 0xB0E3;
        ctx->codes[ctx->ncodes++] = 0xB0EC;
        ctx->codes[ctx->ncodes++] = 0xB0ED;
    }
    if (ctx->ncodes == 0) {
        pthread_mutex_destroy(&ctx->dedup_lock);
        return false;
    }
    if (!sig_diag_lsm_acquire(lsm)) {
        pthread_mutex_destroy(&ctx->dedup_lock);
        return false;
    }
    ctx->has_lsm_ref = true;
    if (!lsm->pRegDci || !lsm->pListDci || !lsm->pRelDci ||
        !lsm->pRegDciStream || !lsm->pLogStreamCfg) {
        sig_diag_lsm_release(lsm);
        ctx->has_lsm_ref = false;
        pthread_mutex_destroy(&ctx->dedup_lock);
        return false;
    }
    uint8_t reg_buf[256] = {0}, sig_buf[128] = {0};
    bool registered = lsm->pRegDci(&ctx->client_id, reg_buf, 0, sig_buf, (void *)dci_noop_cb) == DIAG_DCI_NO_ERROR;
    if (!registered || lsm->pListDci(reg_buf) != DIAG_DCI_NO_ERROR) {
        if (registered) lsm->pRelDci(&ctx->client_id);
        sig_diag_lsm_release(lsm);
        ctx->has_lsm_ref = false;
        pthread_mutex_destroy(&ctx->dedup_lock);
        return false;
    }
    g_sig_dci_ctx = ctx;
    atomic_store(&ctx->active, true);
    if (lsm->pRegDciStream(sig_dci_log_cb, sig_dci_evt_cb) != DIAG_DCI_NO_ERROR ||
        lsm->pLogStreamCfg(ctx->client_id, 1, ctx->codes, ctx->ncodes) != DIAG_DCI_NO_ERROR) {
        atomic_store(&ctx->active, false);
        g_sig_dci_ctx = NULL;
        lsm->pRelDci(&ctx->client_id);
        sig_diag_lsm_release(lsm);
        ctx->has_lsm_ref = false;
        pthread_mutex_destroy(&ctx->dedup_lock);
        return false;
    }
    return true;
}

static void sig_dci_stop(SigDciCtx *ctx) {
    atomic_store(&ctx->active, false);
    if (ctx->has_lsm_ref && ctx->lsm) {
        if (ctx->lsm->pLogStreamCfg && ctx->ncodes > 0)
            ctx->lsm->pLogStreamCfg(ctx->client_id, 0, ctx->codes, ctx->ncodes);
        if (ctx->lsm->pRelDci)
            ctx->lsm->pRelDci(&ctx->client_id);
        g_sig_dci_ctx = NULL;
        sig_diag_lsm_release(ctx->lsm);
        ctx->has_lsm_ref = false;
        pthread_mutex_destroy(&ctx->dedup_lock);
    }
}

/* Optional, opt-in DIAG secure-frame metadata. The callback only enqueues
 * observations. The capture thread writes both sources in one sequence space. */
#ifdef SIG_ENABLE_DIAG_AUX

#define SIG_DIAG_AUX_MAX 8192
#define SIG_DIAG_QUEUE_CAP 1024
#define SIG_DIAG_EMIT_CAP 1024
#define SIG_DIAG_SEEN_HASH 2048

typedef struct {
    uint16_t log_id, item_len;
    uint32_t diag_seq;
    uint64_t mono_ms, wall_us, mono_us;
} SigDiagObservation;

typedef struct {
    pthread_mutex_t lock;
    atomic_bool stop;
    SigDiagObservation queued[SIG_DIAG_QUEUE_CAP];
    SigDiagObservation seen[SIG_DIAG_EMIT_CAP];
    uint16_t seen_hash[SIG_DIAG_SEEN_HASH];
    size_t head, count, seen_next, seen_count;
    unsigned dropped, callbacks, valid_frames, batch_max;
    bool raw_sent, hdlc_sent;
    int raw_rc, hdlc_rc;
    unsigned mask_acks, mask_rejected;
    uint8_t frame[SIG_DIAG_AUX_MAX];
    size_t frame_len;
    bool escaped, overflow, hdlc_seen;
    bool include_lte;
    atomic_uint hint_log_id;
    atomic_uint epoch;
    bool filter_mode, want_nr, want_rrc, want_nas;
    atomic_bool mask_ready;
    atomic_uint non_ambr_seq;
    atomic_ullong last_non_ambr_mono;
    SigWakeState *wake;
    SigRawRing *ring;
    SigDiagLsmState *lsm;
} SigDiagAuxCtx;

/* Static storage remains valid until process exit if a vendor call stalls. */
static SigDiagAuxCtx g_sig_diag_aux = { .lock = PTHREAD_MUTEX_INITIALIZER };

static const char *sig_diag_aux_direction(uint16_t log_id) {
    switch (log_id) {
        case 0xB80B: case 0xB801: case 0xB0ED: case 0xB0E3: return "uplink";
        case 0xB80A: case 0xB800: case 0xB0EC: case 0xB0E2: return "downlink";
        case 0xB821: case 0xB0C0: default:                  return "unknown";
    }
}

static const char *sig_diag_aux_layer(uint16_t log_id) {
    switch (log_id) {
        case 0xB80B: case 0xB80A: return "5GMM";
        case 0xB801: case 0xB800: return "5GSM";
        case 0xB0ED: case 0xB0EC: return "EMM";
        case 0xB0E3: case 0xB0E2: return "ESM";
        case 0xB821: case 0xB0C0: return "RRC";
        default:                  return "UNKNOWN";
    }
}

static bool sig_diag_aux_id_valid(const SigDiagAuxCtx *ctx, uint16_t log_id) {
    if (ctx && ctx->filter_mode) {
        if ((log_id >> 8) == 0xB8 && !ctx->want_nr) return false;
        if ((log_id == 0xB821 || log_id == 0xB0C0) ? !ctx->want_rrc : !ctx->want_nas) return false;
    }
    switch (log_id) {
        case 0xB800: case 0xB801: case 0xB80A: case 0xB80B: case 0xB821:
            return true;
        case 0xB0C0: case 0xB0E2: case 0xB0E3: case 0xB0EC: case 0xB0ED:
            return ctx && ctx->include_lte;
        default:
            return false;
    }
}

static size_t sig_diag_obs_hash(uint16_t log_id, uint16_t item_len, uint32_t diag_seq) {
    uint32_t h = (uint32_t)log_id * 2654435761u;
    h ^= (uint32_t)item_len * 2246822519u;
    h ^= diag_seq * 3266489917u;
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    return (size_t)(h & (SIG_DIAG_SEEN_HASH - 1));
}

static void sig_diag_aux_enqueue(SigDiagAuxCtx *ctx, uint16_t log_id, uint16_t item_len,
                                 uint32_t diag_seq) {
    size_t s = sig_diag_obs_hash(log_id, item_len, diag_seq);
    while (ctx->seen_hash[s] != 0) {
        const SigDiagObservation *seen = &ctx->seen[ctx->seen_hash[s] - 1];
        if (seen->log_id == log_id && seen->item_len == item_len && seen->diag_seq == diag_seq)
            return;
        s = (s + 1) & (SIG_DIAG_SEEN_HASH - 1);
    }
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    uint64_t mono_us = sig_mono_us();
    uint64_t now_mono = mono_us / 1000;
    atomic_store(&ctx->hint_log_id, log_id);
    atomic_fetch_add(&ctx->epoch, 1);
    if (log_id != 0xB800 && (log_id >> 8) == 0xB8) {
        atomic_store(&ctx->last_non_ambr_mono, (unsigned long long)now_mono);
        atomic_fetch_add(&ctx->non_ambr_seq, 1);
    }
    sig_wake_signal(ctx->wake, log_id == 0xB800);

    if (ctx->count == SIG_DIAG_QUEUE_CAP) {
        ctx->dropped++;
        return;
    }
    SigDiagObservation observation = { log_id, item_len, diag_seq, now_mono,
        (uint64_t)rt.tv_sec * 1000000ULL + (uint64_t)rt.tv_nsec / 1000, mono_us };
    ctx->queued[(ctx->head + ctx->count) % SIG_DIAG_QUEUE_CAP] = observation;
    ctx->count++;

    if (ctx->seen_count == SIG_DIAG_EMIT_CAP) {
        const SigDiagObservation *old = &ctx->seen[ctx->seen_next];
        size_t hole = sig_diag_obs_hash(old->log_id, old->item_len, old->diag_seq);
        while (ctx->seen_hash[hole] != (uint16_t)(ctx->seen_next + 1)) {
            hole = (hole + 1) & (SIG_DIAG_SEEN_HASH - 1);
        }
        size_t i = hole, j = hole;
        for (;;) {
            j = (j + 1) & (SIG_DIAG_SEEN_HASH - 1);
            uint16_t val = ctx->seen_hash[j];
            if (!val) {
                ctx->seen_hash[i] = 0;
                break;
            }
            const SigDiagObservation *e = &ctx->seen[val - 1];
            size_t nat = sig_diag_obs_hash(e->log_id, e->item_len, e->diag_seq);
            if (((j - nat) & (SIG_DIAG_SEEN_HASH - 1)) >= ((j - i) & (SIG_DIAG_SEEN_HASH - 1))) {
                ctx->seen_hash[i] = val;
                i = j;
            }
        }
        s = sig_diag_obs_hash(log_id, item_len, diag_seq);
        while (ctx->seen_hash[s] != 0) s = (s + 1) & (SIG_DIAG_SEEN_HASH - 1);
    } else {
        ctx->seen_count++;
    }
    ctx->seen[ctx->seen_next] = observation;
    ctx->seen_hash[s] = (uint16_t)(ctx->seen_next + 1);
    ctx->seen_next = (ctx->seen_next + 1) % SIG_DIAG_EMIT_CAP;
}

static void sig_diag_snapshot_locked(SigDiagAuxCtx *ctx, SigCapture *cap) {
    cap->diag_queue_dropped = ctx->dropped;
    cap->diag_callbacks = ctx->callbacks;
    if (cap->metrics) cap->metrics->batch_max = ctx->batch_max;
    cap->diag_valid_frames = ctx->valid_frames;
    cap->diag_pending = (unsigned)ctx->count;
    cap->diag_mask_raw_sent = ctx->raw_sent;
    cap->diag_mask_hdlc_sent = ctx->hdlc_sent;
    cap->diag_mask_raw_rc = ctx->raw_rc;
    cap->diag_mask_hdlc_rc = ctx->hdlc_rc;
    cap->diag_mask_acks = ctx->mask_acks;
    cap->diag_mask_rejected = ctx->mask_rejected;
}

static size_t sig_diag_aux_pop_batch(SigDiagAuxCtx *ctx, SigCapture *cap,
                                     SigDiagObservation *out_items, size_t max_items) {
    size_t popped = 0;
    pthread_mutex_lock(&ctx->lock);
    while (popped < max_items && ctx->count > 0) {
        out_items[popped++] = ctx->queued[ctx->head];
        ctx->head = (ctx->head + 1) % SIG_DIAG_QUEUE_CAP;
        ctx->count--;
    }
    sig_diag_snapshot_locked(ctx, cap);
    pthread_mutex_unlock(&ctx->lock);
    return popped;
}

static enum SigWriteResult sig_diag_write_observation(SigCapture *cap, FILE *out,
                                                      const SigDiagObservation *item,
                                                      bool mark_dropped) {
    const char *dir = sig_diag_aux_direction(item->log_id);
    const char *family = sig_diag_aux_layer(item->log_id);
    const char *rat = ((item->log_id >> 8) == 0xB0) ? "LTE" : "NR";
    bool rrc = (item->log_id == 0xB821 || item->log_id == 0xB0C0);
    char line[864];
    int n = snprintf(line, sizeof(line),
        "{\"capture_id\":\"%s\",\"recv_mono_ms\":%llu,\"ts_ms\":%llu,"
        "\"recv_mono_us\":%llu,\"ts_us\":%llu,\"qxdm_valid\":false,\"seq\":%u,\"qxdm_ts\":\"0000000000000000\",\"log_id\":\"%04X\",\"log_type\":0,\"rat\":\"%s\","
        "\"layer\":\"%s\",\"direction\":\"%s\",\"channel\":\"%s\",\"name\":\"DIAG 观测（内容未知）\","
        "\"source\":\"diag_secure\",\"opaque\":true,\"diag_observed\":true%s,\"diag_seq\":%u,"
        "\"diag_item_len\":%u,\"length\":0,\"record_len\":0,\"payload_hex\":\"\",\"raw_hex\":\"\"}\n",
        cap->id, (unsigned long long)item->mono_ms, (unsigned long long)(item->wall_us / 1000),
        (unsigned long long)item->mono_us, (unsigned long long)item->wall_us,
        cap->count + 1, item->log_id, rat, rrc ? "RRC" : "NAS", dir, rrc ? "UNKNOWN" : family,
        mark_dropped ? ",\"dropped_in_zlog\":true" : "",
        item->diag_seq, item->item_len);
    if (n < 0 || (size_t)n >= sizeof(line)) return SIG_WRITE_ERROR;
    enum SigWriteResult result = sig_write_record(cap, out, line, (size_t)n);
    if (result != SIG_WRITE_OK) return result;
    cap->diag_observed++;
    if (mark_dropped) {
        cap->zlog_missed++;
        SigIdStats *s = sig_id_stats(cap->metrics, item->log_id);
        if (s) s->missed++;
    }
    if (cap->count >= cap->max_records) return SIG_WRITE_RECORD_LIMIT;
    return SIG_WRITE_OK;
}

__attribute__((unused)) static enum SigWriteResult sig_diag_aux_drain(SigDiagAuxCtx *ctx, SigCapture *cap, FILE *out) {
    /* Bound the work per poll so a busy DIAG stream cannot starve zlog. */
    for (unsigned i = 0; i < 16; i++) {
        pthread_mutex_lock(&ctx->lock);
        sig_diag_snapshot_locked(ctx, cap);
        if (!ctx->count) {
            pthread_mutex_unlock(&ctx->lock);
            break;
        }
        SigDiagObservation item = ctx->queued[ctx->head];
        ctx->head = (ctx->head + 1) % SIG_DIAG_QUEUE_CAP;
        ctx->count--;
        cap->diag_pending = (unsigned)ctx->count;
        pthread_mutex_unlock(&ctx->lock);

        enum SigWriteResult result = sig_diag_write_observation(cap, out, &item, false);
        if (result != SIG_WRITE_OK) return result;
    }
    return SIG_WRITE_OK;
}

static uint16_t sig_diag_crc(const uint8_t *buf, size_t len);

static void sig_diag_aux_handle_pkt(SigDiagAuxCtx *ctx, const uint8_t *f, size_t n) {
    if (n >= 16 && f[0] == 0x73 && get_le32(f + 4) == 3 && get_le32(f + 12) == 0x0b) {
        if (get_le32(f + 8) == 0) {
            ctx->mask_acks++;
            atomic_store(&ctx->mask_ready, true);
        }
        else ctx->mask_rejected++;
        return;
    }
    if (n >= 24 && f[0] == 0x98 && f[8] == 0x10) {
        f += 8;
        n -= 8;
    }
    if (n >= 16 && f[0] == 0x10) {
        uint16_t item_len = sig_le16(f + 4), log_id = sig_le16(f + 6);
        if (item_len >= 12 && sig_le16(f + 2) == item_len && n == (size_t)item_len + 4u &&
            sig_diag_aux_id_valid(ctx, log_id)) {
            const uint8_t *raw = f + 4;
            uint64_t qts = 0;
            memcpy(&qts, raw + 4, 8);
            if (ctx->ring && !atomic_load(&ctx->ring->stop) && !atomic_load(&ctx->ring->consumer_failed)) {
                struct timespec rt;
                clock_gettime(CLOCK_REALTIME, &rt);
                uint64_t wall_us = (uint64_t)rt.tv_sec * 1000000ULL + (uint64_t)rt.tv_nsec / 1000ULL;
                sig_ring_push_us(ctx->ring, SIG_SLOT_AUX_RECORD, 0, log_id, 0, qts,
                              sig_mono_us(), wall_us, raw, item_len);
                sig_wake_signal(ctx->wake, false);
            } else {
                sig_diag_aux_enqueue(ctx, log_id, item_len, get_le32(raw + 4));
            }
        }
        return;
    }
    if (n < 24 || f[0] != 0x9e) return;
    uint16_t item_len = sig_le16(f + 20), log_id = sig_le16(f + 22);
    if (n != (size_t)item_len + 20 || !sig_diag_aux_id_valid(ctx, log_id)) return;
    sig_diag_aux_enqueue(ctx, log_id, item_len, get_le32(f + 12));
}

static size_t sig_diag_packet_size(const SigDiagAuxCtx *ctx, const uint8_t *p, size_t rem) {
    if (rem >= 16 && p[0] == 0x73 && get_le32(p + 4) == 3 && get_le32(p + 12) == 0x0b)
        return 16;
    if (rem >= 24 && p[0] == 0x98 && p[8] == 0x10) {
        size_t inner = sig_diag_packet_size(ctx, p + 8, rem - 8);
        return inner ? inner + 8u : 0;
    }
    if (rem >= 16 && p[0] == 0x10) {
        uint16_t l1 = sig_le16(p + 2), l2 = sig_le16(p + 4), log_id = sig_le16(p + 6);
        if (l2 >= 12 && l1 == l2 && (size_t)l2 + 4u <= rem && sig_diag_aux_id_valid(ctx, log_id))
            return (size_t)l2 + 4u;
        return 0;
    }
    if (rem >= 24 && p[0] == 0x9e) {
        uint16_t item_len = sig_le16(p + 20), log_id = sig_le16(p + 22);
        if (item_len >= 4 && (size_t)item_len + 20u <= rem && sig_diag_aux_id_valid(ctx, log_id))
            return (size_t)item_len + 20u;
    }
    return 0;
}

static bool sig_diag_try_non_hdlc(SigDiagAuxCtx *ctx, const uint8_t *buf, size_t len) {
    if (!len) return false;
    size_t off = 0;
    while (off < len) {
        size_t sz = sig_diag_packet_size(ctx, buf + off, len - off);
        if (!sz) return false;
        off += sz;
    }
    off = 0;
    while (off < len) {
        size_t sz = sig_diag_packet_size(ctx, buf + off, len - off);
        if (!sz) break;
        ctx->valid_frames++;
        sig_diag_aux_handle_pkt(ctx, buf + off, sz);
        off += sz;
    }
    return true;
}

static int sig_diag_aux_cb(unsigned char *buf, int len, void *arg) {
    SigDiagAuxCtx *ctx = arg;
    if (!buf || len <= 0 || atomic_load(&ctx->stop)) return 0;
    pthread_mutex_lock(&ctx->lock);
    if (atomic_load(&ctx->stop)) {
        pthread_mutex_unlock(&ctx->lock);
        return 0;
    }
    ctx->callbacks++;
    unsigned epoch = atomic_load(&ctx->epoch);
    if (!ctx->hdlc_seen && ctx->frame_len == 0 && !ctx->escaped && !ctx->overflow &&
        sig_diag_try_non_hdlc(ctx, buf, (size_t)len)) goto batch_done;
    for (int i = 0; i < len && !atomic_load(&ctx->stop); i++) {
        uint8_t value = buf[i];
        if (value == 0x7e) {
            if (!ctx->overflow && !ctx->escaped && ctx->frame_len >= 3 &&
                sig_diag_crc(ctx->frame, ctx->frame_len) == 0xf0b8) {
                ctx->valid_frames++;
                ctx->hdlc_seen = true;
                sig_diag_aux_handle_pkt(ctx, ctx->frame, ctx->frame_len - 2);
            }
            ctx->frame_len = 0;
            ctx->escaped = ctx->overflow = false;
            continue;
        }
        if (ctx->overflow) continue;
        if (ctx->escaped) {
            value ^= 0x20;
            ctx->escaped = false;
        } else if (value == 0x7d) {
            ctx->escaped = true;
            continue;
        }
        if (ctx->frame_len == sizeof(ctx->frame)) ctx->overflow = true;
        else ctx->frame[ctx->frame_len++] = value;
    }
batch_done: {
        unsigned batch = atomic_load(&ctx->epoch) - epoch;
        if (batch > ctx->batch_max) ctx->batch_max = batch;
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

/* CRC16/X.25 + HDLC framing for diag_callback_send_data_hdlc, mirrors
 * u60-rrc-sniff.c / capability 7 so the log-mask command is accepted by both
 * the raw and HDLC callback APIs. */
static const uint16_t sig_diag_crc_tab[16] = {
    0x0000, 0x1081, 0x2102, 0x3183, 0x4204, 0x5285, 0x6306, 0x7387,
    0x8408, 0x9489, 0xa50a, 0xb58b, 0xc60c, 0xd68d, 0xe70e, 0xf78f
};
static uint16_t sig_diag_crc(const uint8_t *in, size_t n) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = in[i];
        crc = (crc >> 4) ^ sig_diag_crc_tab[(crc ^ b) & 0x0f];
        crc = (crc >> 4) ^ sig_diag_crc_tab[(crc ^ (b >> 4)) & 0x0f];
    }
    return crc;
}

static int sig_diag_hdlc_frame(const uint8_t *in, int n, uint8_t *out) {
    uint16_t crc = sig_diag_crc(in, (size_t)n) ^ 0xffff;
    uint8_t tmp[16 + 512 + 2]; int tn = 0;
    for (int i = 0; i < n; i++) tmp[tn++] = in[i];
    tmp[tn++] = (uint8_t)(crc & 0xff); tmp[tn++] = (uint8_t)(crc >> 8);
    int on = 0;
    for (int i = 0; i < tn; i++) {
        uint8_t b = tmp[i];
        if (b == 0x7d) { out[on++] = 0x7d; out[on++] = 0x5d; }
        else if (b == 0x7e) { out[on++] = 0x7d; out[on++] = 0x5e; }
        else out[on++] = b;
    }
    out[on++] = 0x7e;
    return on;
}

static int sig_diag_build_logmask(uint8_t *out, uint32_t equip, uint32_t last_item,
                                  const uint16_t *items, int nitems) {
    uint32_t hdr[4] = { 0x73, 3, equip, last_item };
    memcpy(out, hdr, 16);
    int masklen = (int)(last_item / 8) + 1;
    memset(out + 16, 0, (size_t)masklen);
    for (int i = 0; i < nitems; i++) {
        uint16_t it = items[i];
        if (it <= last_item) out[16 + it / 8] |= (uint8_t)(1u << (it % 8));
    }
    return 16 + masklen;
}

static void *sig_diag_aux_thread(void *arg) {
    SigDiagAuxCtx *ctx = (SigDiagAuxCtx *)arg;
    SigDiagLsmState *lsm = ctx->lsm;
    if (!lsm || !sig_diag_lsm_acquire(lsm)) return NULL;

    if (atomic_load(&ctx->stop) || !lsm->pRegCb || !lsm->pSwitch || !lsm->pSendRaw)
        goto release_lsm;
    lsm->pRegCb(sig_diag_aux_cb, ctx);
    lsm->pSwitch(DIAG_CALLBACK_MODE, NULL);
    usleep(200000);

    static const uint16_t nr_items[] = { 0x800, 0x801, 0x80A, 0x80B, 0x821 };
    static const uint16_t all_items[] = { 0x0C0, 0x0E2, 0x0E3, 0x0EC, 0x0ED,
                                          0x800, 0x801, 0x80A, 0x80B, 0x821 };
    const uint16_t *items = ctx->include_lte ? all_items : nr_items;
    int nitems = ctx->include_lte ? (int)(sizeof(all_items) / sizeof(all_items[0]))
                                  : (int)(sizeof(nr_items) / sizeof(nr_items[0]));
    uint8_t cmd[16 + 512];
    uint16_t enabled[sizeof(all_items) / sizeof(all_items[0])];
    int count = 0;
    for (int i = 0; i < nitems; i++)
        if (sig_diag_aux_id_valid(ctx, 0xB000 | items[i])) enabled[count++] = items[i];
    int clen = sig_diag_build_logmask(cmd, 0x0B, 0x09ff, enabled, count);
    if (!atomic_load(&ctx->stop)) {
        int rc = lsm->pSendRaw(0, cmd, clen);
        pthread_mutex_lock(&ctx->lock);
        ctx->raw_sent = true;
        ctx->raw_rc = rc;
        pthread_mutex_unlock(&ctx->lock);
        if (lsm->pSendHdlc && !atomic_load(&ctx->stop)) {
            uint8_t hdlcbuf[2048];
            int hl = sig_diag_hdlc_frame(cmd, clen, hdlcbuf);
            rc = lsm->pSendHdlc(0, hdlcbuf, hl);
            pthread_mutex_lock(&ctx->lock);
            ctx->hdlc_sent = true;
            ctx->hdlc_rc = rc;
            pthread_mutex_unlock(&ctx->lock);
        }
    }
    while (!atomic_load(&ctx->stop)) usleep(40000);
    lsm->pSwitch(DIAG_NO_LOGGING_MODE, NULL);
release_lsm:
    sig_diag_lsm_release(lsm);
    return NULL;
}

/* Wait for at least one complete post-grace poll. A batch is one event. */
typedef struct { unsigned seen, misses; uint64_t grace_since; } SigSentinel;
static bool sig_sentinel_due(SigSentinel *s, unsigned seq, uint64_t aux,
                             uint64_t last_nr, uint64_t poll_start, uint64_t last_arm,
                             bool fresh) {
    if (fresh || aux < last_nr + 600ULL || aux <= last_arm) {
        *s = (SigSentinel){ .seen = seq };
        return false;
    }
    if (seq == s->seen) return false;
    /* Anchor to the first outstanding hint. A continuous stream of hints
     * must not keep sliding the deadline when the global slot is stuck. */
    if (!s->grace_since) s->grace_since = aux;
    if (poll_start < s->grace_since + 80ULL) return false;
    s->grace_since = 0;
    s->seen = seq;
    if (++s->misses < 3 || poll_start < last_arm + 2000ULL) return false;
    s->misses = 0;
    return true;
}
#endif /* SIG_ENABLE_DIAG_AUX */

static bool sig_source_enabled(const SigSource *src, bool want_nr, bool want_lte,
                               bool want_nas, bool want_rrc) {
    bool is_nr = strcmp(src->rat, "NR") == 0;
    bool is_rrc = strcmp(src->layer, "RRC") == 0;
    if ((is_nr && !want_nr) || (!is_nr && !want_lte)) return false;
    if ((is_rrc && !want_rrc) || (!is_rrc && !want_nas)) return false;
    return true;
}

#ifdef SIG_ENABLE_DIAG_AUX
#define SIG_CROSS_DEDUP_CAP 128
typedef struct {
    SigDedupEntry seen[SIG_CROSS_DEDUP_CAP];
    uint8_t prefix[SIG_CROSS_DEDUP_CAP][SIG_ZLOG_MAX];
    size_t pos;
} SigCrossDedup;
#endif

typedef struct {
    SigRawRing *ring;
    SigCapture *cap;
    const SigSource *sources;
    size_t nsrc;
    FILE *out;
    const char *status_json;
    time_t started;
    int duration_sec;
    bool want_nr, want_lte, want_nas, want_rrc;
#ifdef SIG_ENABLE_DIAG_AUX
    SigDiagAuxCtx *aux_ctx;
    SigCrossDedup *cross;
#endif
    unsigned fragments;
    unsigned errors;
    unsigned truncated_errors;
    unsigned long long raw_bytes;
    const char *reason;
} SigConsumerCtx;

#ifdef SIG_ENABLE_DIAG_AUX
static bool sig_cross_seen(SigConsumerCtx *c, const SigRawSlot *slot, const uint8_t *raw) {
    SigCrossDedup *cross = c->cross;
    size_t len = slot->len;
    if (slot->kind == SIG_SLOT_ZLOG_RECORD && len == SIG_ZLOG_MAX && slot->qxdm_ts &&
        sig_le16(raw) > len) {
        /* Timestamp alone is not unique. The entire stored prefix, including
         * the original length, must agree with an earlier full AUX record. */
        for (size_t i = 0; i < SIG_CROSS_DEDUP_CAP; i++) {
            const SigDedupEntry *e = &cross->seen[i];
            if (e->log_id == slot->log_id && e->qxdm_ts == slot->qxdm_ts &&
                e->rlen == sig_le16(raw) && !memcmp(cross->prefix[i], raw, len))
                return true;
        }
    }
    size_t pos = cross->pos;
    if (sig_dedup_seen_cap(cross->seen, SIG_CROSS_DEDUP_CAP, &cross->pos,
                           slot->log_id, slot->qxdm_ts, raw, len))
        return true;
    /* Only plaintext AUX can exceed the zlog ceiling in this cache. */
    if (len > SIG_ZLOG_MAX) memcpy(cross->prefix[pos], raw, SIG_ZLOG_MAX);
    return false;
}

#endif

/* One bounded alignment per ID, on the consumer only. Queue order breaks
 * ties within a millisecond; diag_seq may wrap and isn't a host timestamp.
 * Neither the QRTR thread nor libdiag callback performs alignment. */
#define SIG_CONSUMER_BATCH 64
#define SIG_ZLOG_RECENT_CAP 256
#define SIG_DIAG_PEND_CAP 1024

typedef struct {
    uint32_t seq;
    uint64_t diag_ms;
    bool matched, ambiguous;
} SigPair;

#ifdef SIG_ENABLE_DIAG_AUX
typedef struct {
    uint16_t log_id, rlen, decl_len;
    uint64_t mono_ms;
    SigPair *output; /* non-NULL only while this batch is being aligned */
} SigZlogRecent;

typedef struct {
    unsigned pairs, penalty, jitter;
} SigAlignment;

typedef struct {
    SigDiagObservation pending[SIG_DIAG_PEND_CAP];
    size_t np;
    SigZlogRecent recent[SIG_ZLOG_RECENT_CAP];
    size_t nz;
    SigPair pairs[SIG_CONSUMER_BATCH];
    uint16_t oi[SIG_DIAG_PEND_CAP], zi[SIG_ZLOG_RECENT_CAP];
    SigAlignment row[SIG_ZLOG_RECENT_CAP + 1];
    /* Two bits per cell; rolling score row plus 64 KiB traceback. */
    uint8_t path[SIG_DIAG_PEND_CAP][SIG_ZLOG_RECENT_CAP / 4];
    bool retired[SIG_DIAG_PEND_CAP];
    bool paired[SIG_DIAG_PEND_CAP];
    unsigned delay_ms[SIG_METRIC_IDS];
} SigMatcher;

static void sig_commit_pair(SigCapture *cap, uint16_t id, uint64_t z_ms, SigPair pair) {
    sig_note_match(cap->metrics, id, pair.diag_ms, z_ms);
    cap->diag_observed++;
    cap->zlog_matched++;
    if (pair.ambiguous) cap->diag_ambiguous++;
}

static bool sig_better(SigAlignment a, SigAlignment b) {
    if (a.pairs != b.pairs) return a.pairs > b.pairs;
    if (a.penalty != b.penalty) return a.penalty < b.penalty;
    return a.jitter < b.jitter;
}

static int sig_pair_cost(const SigDiagObservation *o, const SigZlogRecent *z) {
    if (o->log_id != z->log_id || o->mono_ms + 100 < z->mono_ms ||
        o->mono_ms > z->mono_ms + 600) return -1;
    /* A known original size is stronger evidence than a shared prefix size.
     * Never associate two explicitly different oversized lengths. */
    if (z->rlen == SIG_ZLOG_MAX && z->decl_len > z->rlen) {
        if (o->item_len == z->decl_len) return 0;
        return o->item_len == z->rlen ? 1 : -1;
    }
    return o->item_len == z->rlen ? 0 : -1;
}

/* Reject crossing assignments. Prefer more pairs, then exact length, then
 * closeness to this ID's estimated callback delay. Never widen the window. */
static void sig_align_id(SigMatcher *m, SigCapture *cap, size_t key) {
    uint16_t id = sig_metric_ids[key];
    size_t no = 0, nz = 0;
    for (size_t i = 0; i < m->np; i++)
        if (m->pending[i].log_id == id && !m->retired[i]) m->oi[no++] = (uint16_t)i;
    if (!no) return;
    for (size_t j = 0; j < m->nz; j++)
        if (m->recent[j].log_id == id) m->zi[nz++] = (uint16_t)j;
    if (!nz) return;
    unsigned expected = m->delay_ms[key] ? m->delay_ms[key] - 1 : 200;
    memset(m->row, 0, (nz + 1) * sizeof(m->row[0]));
    enum { SKIP_OBS, SKIP_LOG, PAIR };
    for (size_t i = 0; i < no; i++) {
        const SigDiagObservation *o = &m->pending[m->oi[i]];
        SigAlignment diag = {0};
        for (size_t j = 0; j < nz; j++) {
            const SigZlogRecent *z = &m->recent[m->zi[j]];
            SigAlignment up = m->row[j + 1], best = up;
            unsigned step = SKIP_OBS;
            if (sig_better(m->row[j], best)) { best = m->row[j]; step = SKIP_LOG; }
            int cost = sig_pair_cost(o, z);
            if (cost >= 0) {
                SigAlignment match = diag;
                match.pairs++;
                match.penalty += (unsigned)cost;
                match.jitter += (unsigned)llabs((long long)o->mono_ms - (long long)z->mono_ms - expected);
                if (sig_better(match, best)) { best = match; step = PAIR; }
            }
            diag = up;
            m->row[j + 1] = best;
            unsigned shift = (j % 4) * 2;
            uint8_t *cell = &m->path[i][j / 4];
            *cell = (uint8_t)((*cell & ~(3u << shift)) | (step << shift));
        }
    }
    size_t i = no, j = nz, last_o = 0, last_z = 0;
    unsigned delay_sum = 0, trusted = 0;
    while (i && j) {
        unsigned step = (m->path[i-1][(j-1)/4] >> (((j-1)%4)*2)) & 3u;
        if (step == SKIP_OBS) { i--; continue; }
        if (step == SKIP_LOG) { j--; continue; }
        if (!last_o) { last_o = i; last_z = j; }
        size_t oi = m->oi[--i];
        SigDiagObservation *o = &m->pending[oi];
        SigZlogRecent *z = &m->recent[m->zi[--j]];
        /* Report candidate ambiguity, even when ordering breaks the tie. */
        bool ambiguous = sig_pair_cost(o, z) != 0;
        for (size_t k = 0; !ambiguous && k < nz; k++)
            if (k != j && sig_pair_cost(o, &m->recent[m->zi[k]]) == 0) ambiguous = true;
        for (size_t k = 0; !ambiguous && k < no; k++)
            if (k != i && sig_pair_cost(&m->pending[m->oi[k]], z) == 0) ambiguous = true;
        SigPair pair = {o->diag_seq, o->mono_ms, true, ambiguous};
        if (z->output) *z->output = pair;
        else sig_commit_pair(cap, id, z->mono_ms, pair);
        if (!ambiguous && o->mono_ms >= z->mono_ms) {
            delay_sum += (unsigned)(o->mono_ms - z->mono_ms);
            trusted++;
        }
        m->paired[oi] = true;
    }
    if (trusted) m->delay_ms[key] = (7 * expected + delay_sum / trusted + 4) / 8 + 1;
    /* A later batch cannot match across a committed pair. Unpaired earlier
     * observations still get a header at their normal expiry, in FIFO order. */
    for (size_t k = 0; k < last_z; k++) m->recent[m->zi[k]].log_id = 0;
    for (size_t k = 0; k < last_o; k++) {
        size_t oi = m->oi[k];
        if (m->paired[oi]) m->pending[oi].log_id = 0;
        m->retired[oi] = true;
    }
}

static void sig_align_batch(SigMatcher *m, SigConsumerCtx *c, const SigRawSlot *batch, size_t n) {
    memset(m->pairs, 0, n * sizeof(m->pairs[0]));
    size_t popped = sig_diag_aux_pop_batch(c->aux_ctx, c->cap, m->pending + m->np,
                                           SIG_DIAG_PEND_CAP - m->np);
    memset(m->retired + m->np, 0, popped * sizeof(m->retired[0]));
    m->np += popped;
    memset(m->paired, 0, m->np * sizeof(m->paired[0]));
    size_t added = 0;
    for (size_t i = 0; i < n; i++) {
        const SigRawSlot *s = &batch[i];
        if (s->kind != SIG_SLOT_ZLOG_RECORD || s->len < 12 ||
            !sig_diag_aux_id_valid(c->aux_ctx, s->log_id)) continue;
        if (m->nz == SIG_ZLOG_RECENT_CAP) {
            memmove(m->recent, m->recent + 1, (--m->nz) * sizeof(m->recent[0]));
        }
        m->recent[m->nz++] = (SigZlogRecent){s->log_id, (uint16_t)s->len,
            sig_le16(s->data), s->recv_mono_ms, &m->pairs[i]};
        added++;
    }
    if (m->np && m->nz && (popped || added)) {
        for (size_t k = 0; k < SIG_METRIC_IDS; k++) sig_align_id(m, c->cap, k);
    }
    size_t kept = 0;
    for (size_t i = 0; i < m->nz; i++) {
        if (!m->recent[i].log_id) continue;
        m->recent[i].output = NULL;
        m->recent[kept++] = m->recent[i];
    }
    m->nz = kept;
}

static void sig_expire_pending(SigMatcher *m, SigConsumerCtx *c, bool flush,
                               const char **stop_reason) {
    uint64_t now = monotonic_ms();
    size_t kept = 0;
    for (size_t i = 0; i < m->np; i++) {
        SigDiagObservation *o = &m->pending[i];
        if (!o->log_id) continue;
        if (flush || now >= o->mono_ms + 350 || (m->np == SIG_DIAG_PEND_CAP && !i)) {
            enum SigWriteResult wr = sig_diag_write_observation(c->cap, c->out, o, true);
            if (!sig_write_can_continue(c->cap, wr, stop_reason, &c->errors)) return;
        } else {
            m->pending[kept] = *o;
            m->retired[kept++] = m->retired[i];
        }
    }
    m->np = kept;
    c->cap->diag_pending += (unsigned)kept;
}
#endif
/* Consumer-only: count received ZLOG bodies, not DIAG placeholders or DCI.
 * A raw clock backstep is evidence about order, not a packet-loss counter. */
static void sig_note_clock(SigCapture *c, const SigRawSlot *s, const char *channel) {
    if (s->kind != SIG_SLOT_ZLOG_RECORD) return;
    if (s->qxdm_ts && c->prev_z_ts > s->qxdm_ts) c->zlog_back++;
    c->prev_z_ts = s->qxdm_ts;
    if (s->log_id != 0xB821) return;
    bool nonpcch = channel && strcmp(channel, "PCCH") != 0 && strcmp(channel, "UNKNOWN") != 0;
    if (s->qxdm_ts && c->prev_rrc_ts > s->qxdm_ts) c->b821_back++;
    if (c->prev_rrc_us && s->recv_mono_us >= c->prev_rrc_us) {
        uint64_t dt = s->recv_mono_us - c->prev_rrc_us;
        bool near = dt >= 198000 && dt <= 202000;
        c->b821_pairs++;
        c->b821_200 += near;
        if (nonpcch && c->prev_nonpcch) {
            c->nonpcch_pairs++;
            c->nonpcch_200 += near;
        }
    }
    c->prev_rrc_ts = s->qxdm_ts;
    c->prev_rrc_us = s->recv_mono_us;
    c->prev_nonpcch = nonpcch;
}

static bool sig_emit_consumer_slot(SigConsumerCtx *c, SigAssembler *nr_asm, SigAssembler *lte_asm,
                                   const SigPair *pair,
                                   const SigRawSlot *slot, const char **stop_reason) {
    if (slot->kind == SIG_SLOT_TRUNC_ERR) {
        c->truncated_errors++;
        c->errors++;
        return true;
    }
    const uint8_t *raw = slot->heap_data ? slot->heap_data : slot->data;
    size_t rlen = slot->len;
    const SigSource *src = sig_actual_source((SigSource *)c->sources, c->nsrc, slot->log_id, slot->log_type);
    if (!src || !sig_source_enabled(src, c->want_nr, c->want_lte, c->want_nas, c->want_rrc))
        return true;

    /* Count raw source records, before cross-source dedup and assembly. */
    SigIdStats *stats = sig_id_stats(c->cap->metrics, src->log_id);
    if (stats) {
        if (slot->kind == SIG_SLOT_ZLOG_RECORD) stats->zlog++;
        if (slot->kind == SIG_SLOT_DCI_RECORD) stats->dci++;
        if (slot->kind == SIG_SLOT_AUX_RECORD) stats->aux++;
    }
#ifdef SIG_ENABLE_DIAG_AUX
    if (pair && pair->matched) sig_commit_pair(c->cap, src->log_id, slot->recv_mono_ms, *pair);
    /* Preserve ZLOG/secure correlation even when plaintext AUX arrived first.
     * Suppress duplicate records before feeding the segment assembler. */
    if (c->cap->diag_enabled && c->aux_ctx &&
        (slot->kind == SIG_SLOT_AUX_RECORD || slot->kind == SIG_SLOT_ZLOG_RECORD) &&
        sig_diag_aux_id_valid(c->aux_ctx, src->log_id) &&
        sig_cross_seen(c, slot, raw))
        return true;
#endif

    c->raw_bytes += rlen;
    if (slot->kind == SIG_SLOT_DCI_RECORD) c->cap->dci_records++;

    SigParsed p;
    memset(&p, 0, sizeof(p));
    p.emit = true;
    if (src->log_id == 0xB821 || src->log_id == 0xB0C0) {
        sig_parse_rrc(src, raw, rlen, src->log_id == 0xB821 ? nr_asm : lte_asm, &p);
    } else {
        sig_parse_nas(src, raw, rlen, &p);
    }
    sig_note_clock(c->cap, slot, p.channel);
    if (!p.emit) {
        c->fragments++;
        return true;
    }
    if (!p.rat) p.rat = src->rat;
    if (!p.layer) p.layer = src->layer;
    if (!p.direction) p.direction = src->direction;
    if (!p.channel) p.channel = src->layer;
    if (!p.name) p.name = src->layer;
    if (!p.payload) { p.payload = raw; p.payload_len = rlen; }

    char *line = NULL;
    size_t line_len = 0;
    FILE *record = open_memstream(&line, &line_len);
    if (!record) {
        *stop_reason = "record_format_failed";
        c->errors++;
        c->cap->failed = true;
        return false;
    }
    fprintf(record, "{\"capture_id\":\"%s\",\"recv_mono_ms\":%llu,\"seq\":%u,\"ts_ms\":%llu,\"qxdm_ts\":\"%016llx\","
                    "\"log_id\":\"%04X\",\"log_type\":%u,\"rat\":\"%s\",\"layer\":\"%s\","
                    "\"direction\":\"%s\",\"channel\":\"%s\",\"name\":\"%s\","
                    "\"version\":%u,\"pci\":%u,\"arfcn\":%u,\"pdu_id\":%u,\"segment_id\":%d,"
                    "\"record_len\":%u,\"length\":%u,\"payload_hex\":",
            c->cap->id, (unsigned long long)slot->recv_mono_ms, c->cap->count + 1,
            (unsigned long long)(slot->wall_us / 1000), (unsigned long long)slot->qxdm_ts,
            src->log_id, src->log_type, p.rat, p.layer, p.direction, p.channel, p.name,
            p.version, p.pci, p.arfcn, p.pdu_id, p.segment_id, (unsigned)rlen, (unsigned)p.payload_len);
    sig_hex_json(record, p.payload, p.payload_len);
    fprintf(record, ",\"recv_mono_us\":%llu,\"ts_us\":%llu,\"qxdm_valid\":%s",
            (unsigned long long)slot->recv_mono_us, (unsigned long long)slot->wall_us,
            slot->qxdm_ts ? "true" : "false");
    if (slot->kind == SIG_SLOT_DCI_RECORD)
        fprintf(record, ",\"source\":\"diag_dci\"");
    else if (slot->kind == SIG_SLOT_AUX_RECORD)
        fprintf(record, ",\"source\":\"diag_aux\"");
    if (pair && pair->matched) {
        fprintf(record, ",\"diag_seq\":%u,\"diag_matched\":true", pair->seq);
        if (pair->ambiguous) fputs(",\"diag_ambiguous\":true", record);
    }
    if (p.truncated)
        fprintf(record, ",\"truncated\":true,\"declared_payload_len\":%zu", p.declared_payload_len);
    if (p.incomplete_segments)
        fprintf(record, ",\"incomplete_segments\":true,\"seg_mask\":%u,\"missing_mask\":%u",
                p.seg_mask, p.missing_mask);
    sig_write_session(record, &p.session);
    fprintf(record, ",\"raw_hex\":");
    sig_hex_json(record, raw, rlen);
    fprintf(record, "}\n");
    bool valid = !ferror(record);
    if (fclose(record) != 0 || !valid) {
        free(line);
        *stop_reason = "record_format_failed";
        c->errors++;
        c->cap->failed = true;
        return false;
    }
    enum SigWriteResult status = sig_write_record(c->cap, c->out, line, line_len);
    free(line);
    return sig_write_can_continue(c->cap, status, stop_reason, &c->errors);
}

static void *sig_consumer_thread(void *arg) {
    SigConsumerCtx *c = (SigConsumerCtx *)arg;
    SigRawSlot *batch = calloc(SIG_CONSUMER_BATCH, sizeof(*batch));
    SigAssembler *nr_asm = calloc(1, sizeof(SigAssembler));
    SigAssembler *lte_asm = calloc(1, sizeof(SigAssembler));
#ifdef SIG_ENABLE_DIAG_AUX
    SigMatcher *matcher = c->cap->diag_enabled ? calloc(1, sizeof(*matcher)) : NULL;
    c->cross = c->cap->diag_enabled ? calloc(1, sizeof(*c->cross)) : NULL;
#endif
    if (!batch || !nr_asm || !lte_asm
#ifdef SIG_ENABLE_DIAG_AUX
        || (c->cap->diag_enabled && (!matcher || !c->cross))
#endif
    ) {
        c->reason = "record_format_failed";
        c->errors++;
        c->cap->failed = true;
        snprintf(c->ring->consumer_reason, sizeof(c->ring->consumer_reason), "%s", c->reason);
        atomic_store(&c->ring->consumer_failed, true);
        sig_wake_signal(c->ring->wake, false);
        goto cleanup;
    }

    uint64_t last_status = monotonic_ms();
    const char *stop_reason = "completed";

    for (;;) {
        size_t nbatch = 0;
        bool done_flag = false;

        pthread_mutex_lock(&c->ring->lock);
        /* A stop request precedes producer teardown. Wait for its final signal
         * rather than spinning or exiting before in-flight records arrive. */
        while (c->ring->count == 0 && !c->ring->producer_done) {
            struct timespec ts;
            clock_gettime(c->ring->cond_clock, &ts);
            ts.tv_nsec += 50000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            if (c->ring->cond_inited) {
                int rc = pthread_cond_timedwait(&c->ring->not_empty, &c->ring->lock, &ts);
                if (rc == ETIMEDOUT) break;
            } else {
                pthread_mutex_unlock(&c->ring->lock);
                usleep(20000);
                pthread_mutex_lock(&c->ring->lock);
                break;
            }
        }
        c->cap->ring_dropped = c->ring->dropped;
        while (nbatch < SIG_CONSUMER_BATCH && c->ring->count > 0) {
            batch[nbatch++] = c->ring->slots[c->ring->head];
            c->ring->slots[c->ring->head].heap_data = NULL;
            c->ring->head = (c->ring->head + 1) % SIG_RAW_RING_CAP;
            c->ring->count--;
        }
        done_flag = (c->ring->producer_done && c->ring->count == 0);
        pthread_mutex_unlock(&c->ring->lock);

        const SigPair *pairs = NULL;
#ifdef SIG_ENABLE_DIAG_AUX
        if (matcher && c->aux_ctx) {
            sig_align_batch(matcher, c, batch, nbatch);
            pairs = matcher->pairs;
        }
#endif
        /* The entire dequeued batch belongs to us, even on an early limit. */
        bool keep_going = true;
        for (size_t i = 0; i < nbatch; i++) {
            if (keep_going) {
                keep_going = sig_emit_consumer_slot(c, nr_asm, lte_asm, pairs ? &pairs[i] : NULL,
                                                    &batch[i], &stop_reason);
            }
            free(batch[i].heap_data);
            batch[i].heap_data = NULL;
        }

#ifdef SIG_ENABLE_DIAG_AUX
        if (keep_going && pairs) {
            sig_expire_pending(matcher, c, done_flag, &stop_reason);
            /* If the pending queue was full, drain any remaining callbacks
             * after producer shutdown rather than losing the final batch. */
            if (done_flag && c->cap->diag_pending && !strcmp(stop_reason, "completed")) {
                sig_align_batch(matcher, c, batch, 0);
                sig_expire_pending(matcher, c, true, &stop_reason);
            }
        }
#endif

        if (strcmp(stop_reason, "completed") != 0) {
            c->reason = stop_reason;
            snprintf(c->ring->consumer_reason, sizeof(c->ring->consumer_reason), "%s", stop_reason);
            atomic_store(&c->ring->consumer_failed, true);
            sig_wake_signal(c->ring->wake, false);
            break;
        }
        if (done_flag) break;

        uint64_t now_mono = monotonic_ms();
        if (!c->cap->failed && now_mono - last_status >= 1000ULL) {
            unsigned tot_err = c->errors + atomic_load(&c->ring->poll_errors);
            if (!sig_write_status(c->cap, c->status_json, true, c->started, c->duration_sec,
                                  c->cap->count, c->fragments, tot_err, c->truncated_errors,
                                  c->raw_bytes, "running")) {
                stop_reason = "status_write_failed";
                c->errors++;
                c->cap->failed = true;
                c->reason = stop_reason;
                snprintf(c->ring->consumer_reason, sizeof(c->ring->consumer_reason), "%s", stop_reason);
                atomic_store(&c->ring->consumer_failed, true);
                sig_wake_signal(c->ring->wake, false);
                break;
            }
            last_status = now_mono;
        }
    }

cleanup:
    free(batch);
    free(nr_asm);
    free(lte_asm);
#ifdef SIG_ENABLE_DIAG_AUX
    free(c->cross);
    free(matcher);
#endif
    return NULL;
}

static bool sig_configure_poll(SigCapture *cap, const char *profile, const char *idle) {
    if (!profile || !*profile) profile = "eco";
    if (!strcmp(profile, "eco")) cap->idle_us = 1500;
    else if (!strcmp(profile, "balanced")) cap->idle_us = 750;
    else if (!strcmp(profile, "performance")) cap->idle_us = 250;
    else return false;
    cap->profile = profile;
    if (idle && *idle) {
        if (strlen(idle) > 4 || strspn(idle, "0123456789") != strlen(idle)) return false;
        unsigned long wait = strtoul(idle, NULL, 10);
        if (wait > 5000) return false;
        cap->idle_us = (unsigned)wait;
    }
    return true;
}

typedef struct {
    struct timespec stamp;
    uint64_t next_check, until;
    bool initialized;
} SigPrewarm;

/* u60-nas-ctl touches the existing lock before CFUN=1 / RAT / PLMN changes.
 * Sample its metadata at most every 10 ms; stale hints from older runs are
 * ignored. Use monotonic time for the bounded high-rate window. */
static bool sig_prewarm(SigPrewarm *w, SigCapture *cap, int fd, uint64_t now) {
    if (now >= w->next_check) {
        w->next_check = now + 10;
        struct stat st;
        if (!fstat(fd, &st)) {
            if (w->initialized && (st.st_mtim.tv_sec != w->stamp.tv_sec ||
                                   st.st_mtim.tv_nsec != w->stamp.tv_nsec)) {
                w->until = now + 6000;
                atomic_fetch_add(&cap->prewarm_count, 1);
            }
            w->initialized = true;
            w->stamp = st.st_mtim;
        }
        atomic_store(&cap->prewarm_active, now < w->until);
    }
    return now < w->until;
}

typedef struct { uint16_t id; uint8_t type; } SigQuery;
typedef struct {
    SigQuery global, dedicated[3];
    bool sequential;
    size_t count, next;
    uint64_t last_ms, interval_ms;
} SigPollPlan;

static SigPollPlan sig_poll_plan(bool nr, bool lte_zlog, bool nas, bool rrc) {
    SigPollPlan p = { .global = { nas ? (nr ? 0xB80B : 0xB0ED) : (nr ? 0xB821 : 0xB0C0), 0 } };
    if (nas && nr) {
        p.dedicated[p.count++] = (SigQuery){0xB800, 1};
        p.dedicated[p.count++] = (SigQuery){0xB800, 2};
    }
    if (nas && lte_zlog) p.dedicated[p.count++] = (SigQuery){0xB0E2, 5};
    if (p.count) {
        p.interval_ms = (rrc ? 25u : 10u) / p.count;
        if (p.interval_ms < 5) p.interval_ms = 5;
    }
    return p;
}

/* Normally revisit the latest slot before another dedicated query or idle wait.
 * The A/B control disables this only for live polls; priming stays identical.
 * Up to three dedicated slots during priming, two for an AMBR wake. */
static size_t sig_poll_queries(SigPollPlan *p, SigQuery out[7], uint64_t now,
                               bool prime, bool ambr) {
    size_t first = 0, n = 0, used = 0;
    if (prime) n = p->count;
    else if (ambr && p->count >= 2) n = 2;
    else if (p->count && now - p->last_ms >= p->interval_ms) {
        first = p->next;
        p->next = (p->next + 1) % p->count;
        n = 1;
    }
    if (n && !prime) p->last_ms = now;
    out[used++] = p->global;
    for (size_t i = 0; i < n; i++) {
        out[used++] = p->dedicated[first + i];
        if (prime || !p->sequential) out[used++] = p->global;
    }
    return used;
}

static int cmd_stream_signaling_mode(const char *out_jsonl, const char *status_json,
                                     int duration_sec, int max_records,
                                     const char *capture_id, const char *explicit_mode) {
    SigCapture cap = {0};
    if (capture_id) {
        size_t n = strlen(capture_id);
        if (!n || n >= sizeof(cap.id) || strspn(capture_id,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != n) return 1;
        memcpy(cap.id, capture_id, n + 1);
    } else {
        snprintf(cap.id, sizeof(cap.id), "%lld-%d-%llu", (long long)time(NULL),
                 (int)getpid(), (unsigned long long)monotonic_ms());
    }
    const char *mode = explicit_mode;
    if (!mode || !*mode) mode = getenv("U60_SIGNALING_MODE");
    if (!mode || !*mode) mode = "all";
    bool want_nr = true, want_lte = true, want_nas = true, want_rrc = true;
    if (strcmp(mode, "all") == 0) {
        /* all RATs and layers */
    } else if (strcmp(mode, "nas") == 0) {
        want_rrc = false;
    } else if (strcmp(mode, "rrc") == 0) {
        want_nas = false;
    } else if (!strcmp(mode, "nr_nas")) {
        want_lte = want_rrc = false;
    } else if (!strcmp(mode, "nr_rrc")) {
        want_lte = want_nas = false;
    } else if (strcmp(mode, "nr") == 0) {
        want_lte = false;
    } else if (strcmp(mode, "lte") == 0) {
        want_nr = false;
    } else {
        printf("{\"ok\":false,\"error\":\"invalid_capture_mode\"}\n");
        return 1;
    }
    cap.capture_mode = mode;
    const char *interleave = getenv("U60_SIGNALING_INTERLEAVE");
    cap.sequential = interleave && !strcmp(interleave, "0");
    if (!sig_configure_poll(&cap, getenv("U60_SIGNALING_PROFILE"), getenv("U60_SIGNALING_IDLE_US"))) {
        puts("{\"ok\":false,\"error\":\"invalid_poll_parameters\"}");
        return 1;
    }
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    setsid();
    for (int fd = 3; fd < 64; fd++) close(fd);
    g_stop = 0;
    if (duration_sec < 0) duration_sec = 0;
    if (duration_sec > 86400) duration_sec = 86400;
    if (max_records <= 0 || max_records > 20000) max_records = SIG_DEFAULT_LIMIT;
    cap.max_records = (unsigned)max_records;

    int lock_fd = open_capture_lock();
    if (lock_fd < 0) {
        printf("{\"ok\":false,\"error\":\"capture_lock_open_failed\"}\n");
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        bool locked = false;
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            for (int r = 0; r < 16; r++) {
                usleep(50000);
                if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
                    locked = true;
                    break;
                }
                if (errno != EWOULDBLOCK && errno != EAGAIN)
                    break;
            }
        }
        if (!locked) {
            close(lock_fd);
            printf("{\"ok\":false,\"error\":\"signaling_capture_already_running\"}\n");
            return 1;
        }
    }

    SigPrewarm prewarm = {0};
    sig_prewarm(&prewarm, &cap, lock_fd, monotonic_ms());
    static SigSource sources[] = {
        { 0xB80B, 0, "NR",  "5GMM", "uplink",   0, {0} },
        { 0xB80A, 0, "NR",  "5GMM", "downlink", 0, {0} },
        { 0xB801, 0, "NR",  "5GSM", "uplink",   0, {0} },
        { 0xB800, 0, "NR",  "5GSM", "unknown",  0, {0} },
        { 0xB800, 1, "NR",  "5GSM", "unknown",  0, {0} },
        { 0xB800, 2, "NR",  "5GSM", "unknown",  0, {0} },
        { 0xB0ED, 0, "LTE", "EMM",  "uplink",   0, {0} },
        { 0xB0EC, 0, "LTE", "EMM",  "downlink", 0, {0} },
        { 0xB0E3, 0, "LTE", "ESM",  "uplink",   0, {0} },
        { 0xB0E2, 0, "LTE", "ESM",  "downlink", 0, {0} },
        { 0xB0E2, 5, "LTE", "ESM",  "downlink", 0, {0} },
        { 0xB821, 0, "NR",  "RRC",  "unknown",  0, {0} },
        { 0xB0C0, 0, "LTE", "RRC",  "unknown",  0, {0} }
    };
    const size_t nsrc = sizeof(sources) / sizeof(sources[0]);
    for (size_t i = 0; i < nsrc; i++) {
        sources[i].last_len = 0;
        memset(sources[i].last_data, 0, sizeof(sources[i].last_data));
    }

    SigWakeState wake;
    sig_wake_init(&wake);
    SigRawRing ring;
    if (!sig_ring_init(&ring, &wake)) {
        sig_wake_destroy(&wake);
        close(lock_fd);
        puts("{\"ok\":false,\"error\":\"ring_alloc_failed\"}");
        return 1;
    }
    SigDiagLsmState lsm = { .mu = PTHREAD_MUTEX_INITIALIZER };
    SigDciCtx dci_ctx;
    memset(&dci_ctx, 0, sizeof(dci_ctx));

    const char *disable_dci = getenv("U60_SIGNALING_DISABLE_DCI");
    if (want_lte && (!disable_dci || strcmp(disable_dci, "1") != 0)) {
        cap.dci_enabled = sig_dci_start(&dci_ctx, &lsm, &ring, want_rrc, want_nas);
    }

    /* Distinct (log_id, log_type) queries: vendor log_type=0 reads the single global
     * latest slot regardless of log_id; when 4G LTE runs on plaintext DCI we strip
     * LTE IDs from QMI zlog so the 5G global slot is never overwritten by 4G. */
    SigPollPlan plan = sig_poll_plan(want_nr, want_lte && !cap.dci_enabled, want_nas, want_rrc);
    plan.sequential = cap.sequential;
    SigQuery poll_queries[7];
    const size_t nqueries = sig_poll_queries(&plan, poll_queries, 0, true, false);

    uint16_t arm_ids[16];
    size_t arm_count = 0;
    for (size_t i = 0; i < nsrc; i++) {
        bool is_lte = strcmp(sources[i].rat, "LTE") == 0;
        if (cap.dci_enabled && is_lte) continue;
        if (!sig_source_enabled(&sources[i], want_nr, want_lte, want_nas, want_rrc)) continue;
        bool seen = false;
        for (size_t j = 0; j < arm_count; j++) if (arm_ids[j] == sources[i].log_id) seen = true;
        if (!seen && arm_count < sizeof(arm_ids) / sizeof(arm_ids[0])) arm_ids[arm_count++] = sources[i].log_id;
    }
    if (arm_count == 0 && !cap.dci_enabled) {
        sig_ring_destroy(&ring);
        sig_wake_destroy(&wake);
        close(lock_fd);
        printf("{\"ok\":false,\"error\":\"invalid_capture_mode\"}\n");
        return 1;
    }

    bool qmi_open = false;
    QmiContext qmi = {0};
    char err[256] = {0};
    time_t started = time(NULL);
    if (!sig_write_status(&cap, status_json, true, started, duration_sec, 0, 0, 0, 0, 0, "starting")) {
        if (cap.dci_enabled) sig_dci_stop(&dci_ctx);
        sig_ring_destroy(&ring);
        sig_wake_destroy(&wake);
        close(lock_fd);
        puts("{\"ok\":false,\"error\":\"status_write_failed\"}");
        return 1;
    }
    if (arm_count > 0) {
        if (open_qmi_service("libzteqmi.so", "zte_qmi_get_service_object_internal_v01",
                             1, 3, 5, &qmi,
                             err, sizeof(err)) != 0) {
            cap.failed = true;
            sig_write_status(&cap, status_json, false, started, duration_sec, 0, 0, 1, 0, 0, err);
            if (cap.dci_enabled) sig_dci_stop(&dci_ctx);
            sig_ring_destroy(&ring);
            sig_wake_destroy(&wake);
            close(lock_fd);
            printf("{\"ok\":false,\"error\":\"%s\"}\n", err);
            return 1;
        }
        qmi_open = true;
        if (zte_arm_zlog_ids_cli(qmi.client, qmi.send, arm_ids, arm_count) != 0) {
            cap.failed = true;
            zte_arm_zlog_switch_cli(qmi.client, qmi.send);
            sig_write_status(&cap, status_json, false, started, duration_sec, 0, 0, 1, 0, 0, "zlog_arm_failed");
            close_qmi_service(&qmi);
            if (cap.dci_enabled) sig_dci_stop(&dci_ctx);
            sig_ring_destroy(&ring);
            sig_wake_destroy(&wake);
            close(lock_fd);
            printf("{\"ok\":false,\"error\":\"zlog_arm_failed\"}\n");
            return 1;
        }
    }

    SigDedupEntry dedup_ring[SIG_DEDUP_RING];
    size_t dedup_pos = 0;
    memset(dedup_ring, 0, sizeof(dedup_ring));

    const char *setup_error = NULL;
    /* Prime distinct query slots before opening output so stale pre-Start blobs are ignored. */
    for (size_t i = 0; i < nqueries && arm_count > 0; i++) {
        uint8_t resp[0x40c];
        int n = sig_fetch_zlog(qmi.client, qmi.send, poll_queries[i].id, poll_queries[i].type, resp);
        if (n == -2) continue; /* Oversized stale cache record, await the next poll. */
        if (n < 0) { setup_error = "zlog_prime_failed"; break; }
        if (n == 0) continue;
        const uint8_t *raw = resp + 8;
        uint16_t aid = sig_le16(raw + 2);
        uint64_t qts = 0;
        memcpy(&qts, raw + 4, 8);
        sig_dedup_seen(dedup_ring, &dedup_pos, aid, qts, raw, (size_t)n);
        SigSource *actual = sig_actual_source(sources, nsrc, aid, poll_queries[i].type);
        if (actual) sig_prime_source(actual, raw, (size_t)n);
    }

    char tmp[PATH_MAX];
    FILE *out = NULL;
    if (!setup_error) {
        out = sig_new_file(out_jsonl, tmp);
        if (!out) setup_error = "output_open_failed";
        else if (rename(tmp, out_jsonl) != 0) {
            fclose(out);
            unlink(tmp);
            setup_error = "output_open_failed";
        }
    }
    if (setup_error) {
        if (qmi_open) {
            zte_arm_zlog_switch_cli(qmi.client, qmi.send);
            close_qmi_service(&qmi);
        }
        if (cap.dci_enabled) sig_dci_stop(&dci_ctx);
        sig_ring_destroy(&ring);
        sig_wake_destroy(&wake);
        cap.failed = true;
        sig_write_status(&cap, status_json, false, started, duration_sec, 0, 0, 1, 0, 0, setup_error);
        close(lock_fd);
        printf("{\"ok\":false,\"error\":\"%s\"}\n", setup_error);
        return 1;
    }

    unsigned fragments = 0, errors = 0, truncated_errors = 0;
    struct { uint16_t id, length; uint64_t ts; } error_keys[32] = {{0}};
    size_t next_error_key = 0;
    unsigned long long raw_bytes = 0;
    const char *reason = "completed";
    uint64_t started_mono = monotonic_ms();
    uint64_t last_rearm = started_mono, last_fresh_mono = 0;
    uint64_t last_nr_global_zlog_mono = started_mono;
    (void)last_nr_global_zlog_mono;
    /* Best-effort telemetry. No extra allocations on the polling path. */
    cap.metrics = calloc(1, sizeof(*cap.metrics));
    const char *trace_opt = getenv("U60_SIGNALING_TRACE_GAPS");
    if (trace_opt && !strcmp(trace_opt, "1")) cap.trace = calloc(1, sizeof(*cap.trace));
    cap.ready = true;
    if (!sig_write_status(&cap, status_json, true, started, duration_sec, cap.count, fragments, errors, truncated_errors, raw_bytes, "running")) {
        reason = "status_write_failed";
        cap.failed = true;
        errors++;
    }
#ifdef SIG_ENABLE_DIAG_AUX
    const char *enable_aux = getenv("U60_SIGNALING_DIAG_AUX");
    const char *force_aux = getenv("U60_SIGNALING_FORCE_DIAG_AUX");
    bool force = force_aux && strcmp(force_aux, "1") == 0;
    int callback_fd = -1;
    SigDiagAuxCtx *aux_ctx = &g_sig_diag_aux;
    pthread_t aux_tid;
    if (!cap.failed && !g_stop && enable_aux && strcmp(enable_aux, "1") == 0 &&
        (want_nr || !cap.dci_enabled) &&
        (force || ((callback_fd = lock_diag_callback()) >= 0 && !diag_peer_active(true)))) {
        pthread_mutex_lock(&aux_ctx->lock);
        aux_ctx->head = aux_ctx->count = aux_ctx->seen_next = aux_ctx->seen_count = 0;
        aux_ctx->batch_max = aux_ctx->dropped = aux_ctx->callbacks = aux_ctx->valid_frames = 0;
        aux_ctx->raw_sent = aux_ctx->hdlc_sent = false;
        aux_ctx->raw_rc = aux_ctx->hdlc_rc = 0;
        aux_ctx->mask_acks = aux_ctx->mask_rejected = 0;
        aux_ctx->frame_len = 0;
        aux_ctx->escaped = aux_ctx->overflow = aux_ctx->hdlc_seen = false;
        memset(aux_ctx->seen_hash, 0, sizeof(aux_ctx->seen_hash));
        atomic_store(&aux_ctx->mask_ready, false);
        aux_ctx->filter_mode = true;
        aux_ctx->want_nr = want_nr;
        aux_ctx->want_rrc = want_rrc;
        aux_ctx->want_nas = want_nas;
        aux_ctx->include_lte = (want_lte && !cap.dci_enabled);
        atomic_store(&aux_ctx->hint_log_id, 0);
        atomic_store(&aux_ctx->epoch, 0);
        atomic_store(&aux_ctx->non_ambr_seq, 0);
        atomic_store(&aux_ctx->last_non_ambr_mono, 0);
        aux_ctx->wake = &wake;
        aux_ctx->ring = &ring;
        aux_ctx->lsm = &lsm;
        atomic_store(&aux_ctx->stop, false);
        pthread_mutex_unlock(&aux_ctx->lock);
        cap.diag_enabled = pthread_create(&aux_tid, NULL, sig_diag_aux_thread, aux_ctx) == 0;
    }
    if (!cap.diag_enabled && callback_fd >= 0) { close(callback_fd); callback_fd = -1; }
#endif

    SigConsumerCtx cons_ctx;
    memset(&cons_ctx, 0, sizeof(cons_ctx));
    cons_ctx.ring = &ring;
    cons_ctx.cap = &cap;
    cons_ctx.sources = sources;
    cons_ctx.nsrc = nsrc;
    cons_ctx.out = out;
    cons_ctx.status_json = status_json;
    cons_ctx.started = started;
    cons_ctx.duration_sec = duration_sec;
    cons_ctx.want_nr = want_nr;
    cons_ctx.want_lte = want_lte;
    cons_ctx.want_nas = want_nas;
    cons_ctx.want_rrc = want_rrc;
    cons_ctx.reason = "completed";
#ifdef SIG_ENABLE_DIAG_AUX
    cons_ctx.aux_ctx = aux_ctx;
#endif
    pthread_t consumer_tid;
    bool consumer_started = false;
    if (!cap.failed && !g_stop) {
        if (pthread_create(&consumer_tid, NULL, sig_consumer_thread, &cons_ctx) == 0) {
            consumer_started = true;
        } else {
            reason = "consumer_thread_failed";
            cap.failed = true;
            errors++;
        }
    }

    if (consumer_started) sig_check_scheduler(&cap, arm_count > 0);

    bool next_woken_ambr = false;
#ifdef SIG_ENABLE_DIAG_AUX
    SigSentinel sentinel = {0};
#endif

    while (consumer_started && !g_stop && !atomic_load(&ring.consumer_failed)) {
        uint64_t now_mono = monotonic_ms();
        if (duration_sec > 0 && now_mono - started_mono >= (uint64_t)duration_sec * 1000ULL) {
            reason = "duration";
            break;
        }
        /* In continuous capture mode (duration_sec == 0), auto-stop if all UI clients
         * have been closed for > 180 seconds so unplugged s2idle deep sleep is preserved. */
        if (duration_sec == 0 && now_mono - started_mono >= 30000ULL) {
            struct stat ast;
            time_t now_s = time(NULL);
            if (stat(SIG_CLIENT_ACTIVE, &ast) == 0 && now_s > ast.st_mtime && (now_s - ast.st_mtime) > 180) {
                reason = "idle_client_timeout";
                break;
            }
        }
        if (arm_count == 0) {
            sig_wake_wait_us(&wake, 50000, NULL);
            continue;
        }
        bool warming = sig_prewarm(&prewarm, &cap, lock_fd, now_mono);
        bool fresh = false;
        bool had_err = false;
        struct timespec loop_t0;
        clock_gettime(CLOCK_MONOTONIC, &loop_t0);
        SigQuery loop_queries[7];
        if (cap.diag_enabled && (warming || !cap.idle_us || sig_in_burst(now_mono, started_mono, last_fresh_mono)))
            sig_wake_before_burst_poll(&wake, &next_woken_ambr);
        size_t nloop = sig_poll_queries(&plan, loop_queries, now_mono, false, next_woken_ambr);
        if (cap.trace && next_woken_ambr && plan.count >= 2) cap.trace->paired_wakes++;
        next_woken_ambr = false;

        for (size_t i = 0; i < nloop && !g_stop && !atomic_load(&ring.consumer_failed); i++) {
            uint8_t resp[0x40c];
            uint64_t query_start = sig_mono_us();
            int fetched = sig_fetch_zlog(qmi.client, qmi.send, loop_queries[i].id, loop_queries[i].type, resp);
            uint64_t query_end = sig_mono_us();
            if (cap.trace) sig_trace_read(cap.trace, loop_queries[i].id, loop_queries[i].type,
                                          fetched, query_start, query_end, warming);
            if (cap.metrics) sig_measure_query(cap.metrics, loop_queries[i].type, fetched, query_start, query_end);
            uint64_t recv_mono_ms = query_end / 1000ULL;
            if (fetched == -2) {
                uint16_t id = sig_le16(resp + 10), length = sig_le16(resp + 8);
                uint64_t ts = (uint64_t)get_le32(resp + 12) | ((uint64_t)get_le32(resp + 16) << 32);
                bool duplicate = false;
                for (size_t key = 0; key < sizeof(error_keys) / sizeof(error_keys[0]); key++) {
                    if (error_keys[key].id == id && error_keys[key].length == length && error_keys[key].ts == ts) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    error_keys[next_error_key].id = id;
                    error_keys[next_error_key].length = length;
                    error_keys[next_error_key].ts = ts;
                    next_error_key = (next_error_key + 1) % (sizeof(error_keys) / sizeof(error_keys[0]));
                    sig_ring_push_us(&ring, SIG_SLOT_TRUNC_ERR, loop_queries[i].type, id, length,
                                  ts, query_end, 0, NULL, 0);
                }
                continue;
            }
            if (fetched < 0) { atomic_fetch_add(&ring.poll_errors, 1); had_err = true; continue; }
            if (fetched < 12) continue;
            size_t rlen = (size_t)fetched;
            const uint8_t *raw = resp + 8;
            uint16_t actual_id = sig_le16(raw + 2);
            SigSource *src = sig_actual_source(sources, nsrc, actual_id, loop_queries[i].type);
            if (!src || !sig_source_enabled(src, want_nr, want_lte, want_nas, want_rrc)) continue;
            if (cap.dci_enabled && !strcmp(src->rat, "LTE")) continue;
            if (src->last_len == rlen && memcmp(src->last_data, raw, rlen) == 0) continue;
            sig_prime_source(src, raw, rlen);

            uint64_t qxdm_ts = 0;
            memcpy(&qxdm_ts, raw + 4, 8);
            if (sig_dedup_seen(dedup_ring, &dedup_pos, actual_id, qxdm_ts, raw, rlen)) continue;

            fresh = true;
            if (strcmp(src->rat, "NR") == 0 && actual_id != 0xB800) {
                last_nr_global_zlog_mono = recv_mono_ms;
#ifdef SIG_ENABLE_DIAG_AUX
                sentinel.misses = 0;
#endif
            }
            struct timespec rt;
            clock_gettime(CLOCK_REALTIME, &rt);
            uint64_t wall_us = (uint64_t)rt.tv_sec * 1000000ULL + (uint64_t)rt.tv_nsec / 1000ULL;
            sig_ring_push_us(&ring, SIG_SLOT_ZLOG_RECORD, src->log_type, actual_id, 0, qxdm_ts,
                          query_end, wall_us, raw, rlen);
        }

        if (fresh) last_fresh_mono = monotonic_ms();
        struct timespec loop_t1;
        clock_gettime(CLOCK_MONOTONIC, &loop_t1);
        long long elapsed_us = (long long)(loop_t1.tv_sec - loop_t0.tv_sec) * 1000000LL
                             + (long long)(loop_t1.tv_nsec - loop_t0.tv_nsec) / 1000LL;
        if (!had_err && elapsed_us >= 0 && cap.metrics)
            sig_sample(&cap.metrics->times[T_POLL], (uint64_t)elapsed_us);
        if (!g_stop && !had_err && !atomic_load(&ring.consumer_failed)) {
            bool rearm;
#ifdef SIG_ENABLE_DIAG_AUX
            if (want_nr && cap.diag_enabled && atomic_load(&aux_ctx->mask_ready)) {
                unsigned seq = atomic_load(&aux_ctx->non_ambr_seq);
                uint64_t aux = atomic_load(&aux_ctx->last_non_ambr_mono);
                rearm = sig_sentinel_due(&sentinel, seq, aux, last_nr_global_zlog_mono,
                                         now_mono, last_rearm, fresh);
            } else
#endif
            {
                rearm = !warming && !fresh && now_mono >= last_rearm + 5000ULL &&
                        (!last_fresh_mono || now_mono >= last_fresh_mono + 2000ULL);
            }
            if (rearm) {
                atomic_fetch_add(&cap.zlog_rearms, 1);
                if (zte_arm_zlog_ids_cli(qmi.client, qmi.send, arm_ids, arm_count) != 0)
                    atomic_fetch_add(&ring.poll_errors, 1);
                last_rearm = monotonic_ms();
            }
        }
        if (!g_stop && !fresh && !atomic_load(&ring.consumer_failed)) {
            if (had_err) {
                if (cap.metrics) cap.metrics->waited = true;
                uint64_t before = cap.trace ? sig_mono_us() : 0;
                sig_wake_wait_us(&wake, 2000, &next_woken_ambr);
                if (cap.trace) cap.trace->current.wait_us += sig_mono_us() - before;
            } else {
                uint64_t idle_check_mono = monotonic_ms();
                bool in_burst = warming || !cap.idle_us || sig_in_burst(idle_check_mono, started_mono, last_fresh_mono);
                if (in_burst) {
                    if (elapsed_us >= 0 && elapsed_us < 50) {
                        uint64_t before = cap.trace ? sig_mono_us() : 0;
                        usleep(200);
                        if (cap.trace) cap.trace->current.wait_us += sig_mono_us() - before;
                    }
                } else {
                    if (cap.metrics) cap.metrics->waited = true;
                    bool woken_ambr = false;
                    uint64_t before = cap.trace ? sig_mono_us() : 0;
                    if (sig_wake_wait_us(&wake, cap.idle_us, &woken_ambr)) {
                        last_fresh_mono = monotonic_ms();
                        next_woken_ambr = woken_ambr;
                    }
                    if (cap.trace) cap.trace->current.wait_us += sig_mono_us() - before;
                }
            }
        }
    }

    atomic_store(&ring.stop, true);
    bool shutdown_timeout = false;
    if (g_stop && strcmp(reason, "completed") == 0) reason = "stopped";

#ifdef SIG_ENABLE_DIAG_AUX
    if (cap.diag_enabled) {
        atomic_store(&aux_ctx->stop, true);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 2;
        shutdown_timeout = pthread_timedjoin_np(aux_tid, NULL, &until) != 0;
        if (pthread_mutex_trylock(&aux_ctx->lock) == 0) {
            aux_ctx->wake = NULL;
            aux_ctx->ring = NULL;
            pthread_mutex_unlock(&aux_ctx->lock);
        }
    }
#endif
    if (cap.dci_enabled && !shutdown_timeout) sig_dci_stop(&dci_ctx);

    if (consumer_started) {
        pthread_mutex_lock(&ring.lock);
        ring.producer_done = true;
        if (ring.cond_inited) pthread_cond_signal(&ring.not_empty);
        pthread_mutex_unlock(&ring.lock);
        pthread_join(consumer_tid, NULL);

        fragments = cons_ctx.fragments;
        errors = cons_ctx.errors + atomic_load(&ring.poll_errors);
        truncated_errors = cons_ctx.truncated_errors;
        raw_bytes = cons_ctx.raw_bytes;
        if (atomic_load(&ring.consumer_failed) && ring.consumer_reason[0]) {
            reason = ring.consumer_reason;
        }
    } else {
        errors += atomic_load(&ring.poll_errors);
    }

#ifdef SIG_ENABLE_DIAG_AUX
    if (cap.diag_enabled && pthread_mutex_trylock(&aux_ctx->lock) == 0) {
        sig_diag_snapshot_locked(aux_ctx, &cap);
        pthread_mutex_unlock(&aux_ctx->lock);
    }
#endif

    cap.diag_shutdown_timeout = shutdown_timeout;
    if (shutdown_timeout) { cap.failed = true; errors++; reason = "diag_shutdown_timeout"; }
    pthread_mutex_lock(&ring.lock);
    cap.ring_dropped = ring.dropped;
    pthread_mutex_unlock(&ring.lock);

    if (fclose(out) != 0) { reason = "output_write_failed"; errors++; cap.failed = true; }
    if (qmi_open) {
        if (zte_arm_zlog_switch_cli(qmi.client, qmi.send) != 0) {
            if (!cap.failed) reason = "ambr_restore_failed";
            errors++;
            cap.failed = true;
        }
        close_qmi_service(&qmi);
    }
    if (!sig_write_status(&cap, status_json, false, started, duration_sec, cap.count, fragments, errors, truncated_errors, raw_bytes, reason)) {
        reason = "status_write_failed"; cap.failed = true;
    }
    free(cap.trace);
    free(cap.metrics);
    if (shutdown_timeout) {
        /* Live vendor threads may still reference this stack. Do not return,
         * run library destructors or destroy their synchronization objects. */
        puts("{\"ok\":false,\"error\":\"diag_shutdown_timeout\"}");
        fflush(stdout);
        _Exit(1);
    }
#ifdef SIG_ENABLE_DIAG_AUX
    if (callback_fd >= 0) close(callback_fd);
#endif
    sig_ring_destroy(&ring);
    sig_wake_destroy(&wake);
    flock(lock_fd, LOCK_UN);
    close(lock_fd);
    printf("{\"ok\":%s,\"count\":%u,\"reason\":\"%s\"}\n", cap.failed ? "false" : "true", cap.count, reason);
    return cap.failed ? 1 : 0;
}

/* -------------------- 8. Onboard FM11NT082C / NTAG I2C NFC Wi-Fi Tap-to-Connect -------------------- */

#include <sys/ioctl.h>
#ifndef I2C_RETRIES
#define I2C_RETRIES 0x0701
#endif
#ifndef I2C_TIMEOUT
#define I2C_TIMEOUT 0x0702
#endif
#ifndef I2C_SLAVE
#define I2C_SLAVE   0x0703
#endif

#define FM11_I2C_DEV        "/dev/i2c-3"
#define FM11_SLAVE_ADDR     0x57
#define FM11_CSN_GPIO       498  /* Stock 5.15 sysfs GPIO number (base 379 + 119) */
#define FM11_CSN_TLMM_LINE  119  /* Mainline 7.3+ TLMM f000000.pinctrl line offset */

/* Self-contained Linux GPIO chardev v2 ABI for kernels without /sys/class/gpio (e.g. 7.3+) */
struct u60_gpiochip_info {
    char name[32];
    char label[32];
    uint32_t lines;
};

struct u60_gpio_v2_line_values {
    uint64_t bits;
    uint64_t mask;
};

struct u60_gpio_v2_line_attribute {
    uint32_t id;
    uint32_t padding;
    union {
        uint64_t flags;
        uint64_t values;
        uint32_t debounce_period_us;
    };
};

struct u60_gpio_v2_line_config_attribute {
    struct u60_gpio_v2_line_attribute attr;
    uint64_t mask;
};

struct u60_gpio_v2_line_config {
    uint64_t flags;
    uint32_t num_attrs;
    uint32_t padding[5];
    struct u60_gpio_v2_line_config_attribute attrs[10];
};

struct u60_gpio_v2_line_request {
    uint32_t offsets[64];
    char consumer[32];
    struct u60_gpio_v2_line_config config;
    uint32_t num_lines;
    uint32_t event_buffer_size;
    uint32_t padding[5];
    int32_t fd;
};

#define U60_GPIO_V2_LINE_FLAG_OUTPUT         (1ULL << 3)
#define U60_GPIO_V2_LINE_ATTR_ID_OUTPUT_VALS 2U
#define U60_GPIO_GET_CHIPINFO_IOCTL          _IOR(0xB4, 0x01, struct u60_gpiochip_info)
#define U60_GPIO_V2_GET_LINE_IOCTL           _IOWR(0xB4, 0x07, struct u60_gpio_v2_line_request)
#define U60_GPIO_V2_LINE_SET_VALUES_IOCTL    _IOWR(0xB4, 0x0F, struct u60_gpio_v2_line_values)

static int g_fm11_line_fd = -1;

static int fm11_open_tlmm_chardev_line(uint32_t line_offset, int init_val) {
    for (int idx = 0; idx < 16; idx++) {
        char cpath[64];
        snprintf(cpath, sizeof(cpath), "/dev/gpiochip%d", idx);
        int cfd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (cfd < 0)
            continue;
        struct u60_gpiochip_info cinfo;
        memset(&cinfo, 0, sizeof(cinfo));
        if (ioctl(cfd, U60_GPIO_GET_CHIPINFO_IOCTL, &cinfo) == 0) {
            bool is_tlmm = (strstr(cinfo.label, "f000000.pinctrl") != NULL) ||
                           (strstr(cinfo.label, "tlmm") != NULL) ||
                           (cinfo.lines == 133);
            if (is_tlmm && line_offset < cinfo.lines) {
                struct u60_gpio_v2_line_request req;
                memset(&req, 0, sizeof(req));
                req.offsets[0] = line_offset;
                snprintf(req.consumer, sizeof(req.consumer), "u60-fm11-csn");
                req.num_lines = 1;
                req.config.flags = U60_GPIO_V2_LINE_FLAG_OUTPUT;
                req.config.num_attrs = 1;
                req.config.attrs[0].attr.id = U60_GPIO_V2_LINE_ATTR_ID_OUTPUT_VALS;
                req.config.attrs[0].attr.values = init_val ? 1ULL : 0ULL;
                req.config.attrs[0].mask = 1ULL;
                if (ioctl(cfd, U60_GPIO_V2_GET_LINE_IOCTL, &req) == 0 && req.fd >= 0) {
                    close(cfd);
                    return req.fd;
                }
            }
        }
        close(cfd);
    }
    return -1;
}

static void fm11_gpio_set(int gpio, int val) {
    if (access("/sys/class/gpio", F_OK) == 0) {
        char p_val[64], p_dir[64];
        snprintf(p_val, sizeof(p_val), "/sys/class/gpio/gpio%d/value", gpio);
        if (access(p_val, F_OK) != 0) {
            int efd = open("/sys/class/gpio/export", O_WRONLY);
            if (efd >= 0) {
                char gs[16];
                int gl = snprintf(gs, sizeof(gs), "%d", gpio);
                if (write(efd, gs, (size_t)gl) < 0) {}
                close(efd);
                usleep(15000);
            }
        }
        snprintf(p_dir, sizeof(p_dir), "/sys/class/gpio/gpio%d/direction", gpio);
        int dfd = open(p_dir, O_WRONLY);
        if (dfd >= 0) {
            if (write(dfd, "out", 3) < 0) {}
            close(dfd);
        }
        int vfd = open(p_val, O_WRONLY);
        if (vfd >= 0) {
            if (write(vfd, val ? "1" : "0", 1) < 0) {}
            close(vfd);
        }
        return;
    }

    if (g_fm11_line_fd < 0) {
        g_fm11_line_fd = fm11_open_tlmm_chardev_line(FM11_CSN_TLMM_LINE, val);
        return;
    }
    struct u60_gpio_v2_line_values lv;
    memset(&lv, 0, sizeof(lv));
    lv.bits = val ? 1ULL : 0ULL;
    lv.mask = 1ULL;
    (void)ioctl(g_fm11_line_fd, U60_GPIO_V2_LINE_SET_VALUES_IOCTL, &lv);
}

static void fm11_gpio_release(void) {
    if (g_fm11_line_fd >= 0) {
        usleep(5000);
        close(g_fm11_line_fd);
        g_fm11_line_fd = -1;
    }
}

static const char *fm11_resolve_i2c_dev(char *buf, size_t cap) {
    DIR *d = opendir("/sys/bus/platform/devices/99c000.i2c");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            unsigned bus_id = 0;
            if (sscanf(de->d_name, "i2c-%u", &bus_id) == 1) {
                snprintf(buf, cap, "/dev/i2c-%u", bus_id);
                closedir(d);
                return buf;
            }
        }
        closedir(d);
    }
    snprintf(buf, cap, "%s", FM11_I2C_DEV);
    return buf;
}

static int fm11_ee_read(int fd, uint16_t addr, uint8_t *out, size_t len) {
    uint8_t hdr[2] = { (uint8_t)(addr >> 8), (uint8_t)(addr & 0xff) };
    if (write(fd, hdr, 2) != 2)
        return -1;
    ssize_t r = read(fd, out, len);
    return (r == (ssize_t)len) ? 0 : -1;
}

static int fm11_ee_write_page(int fd, uint16_t addr, const uint8_t *data, size_t len) {
    if (len == 0 || len > 16) return -1;
    uint8_t buf[18];
    buf[0] = (uint8_t)(addr >> 8);
    buf[1] = (uint8_t)(addr & 0xff);
    memcpy(buf + 2, data, len);
    ssize_t w = write(fd, buf, len + 2);
    if (w != (ssize_t)(len + 2))
        return -1;
    usleep(10000); /* FM11 EEPROM page program time */
    return 0;
}

static int fm11_ee_write(int fd, uint16_t addr, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        uint16_t cur = (uint16_t)(addr + off);
        size_t page_rem = 16 - (cur & 0x0f);
        size_t chunk = (len - off < page_rem) ? (len - off) : page_rem;
        if (fm11_ee_write_page(fd, cur, data + off, chunk) != 0)
            return -1;
        off += chunk;
    }
    return 0;
}

static int fm11_write_reg(int fd, uint16_t reg, uint8_t val) {
    uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff), val };
    if (write(fd, buf, 3) != 3)
        return -1;
    usleep(10000);
    return 0;
}

static void wsc_put_be16(uint8_t *b, size_t *pos, uint16_t v) {
    b[(*pos)++] = (uint8_t)(v >> 8);
    b[(*pos)++] = (uint8_t)(v & 0xff);
}

static void wsc_put_tlv(uint8_t *b, size_t *pos, uint16_t tag, const void *val, uint16_t len) {
    wsc_put_be16(b, pos, tag);
    wsc_put_be16(b, pos, len);
    if (len > 0 && val) {
        memcpy(b + *pos, val, len);
        *pos += len;
    }
}

static size_t build_wfa_wsc_ndef_tlv(const char *ssid, const char *enc, const char *key,
                                     uint8_t *tlv_out, size_t cap) {
    if (!ssid || !*ssid || cap < 256) return 0;
    uint8_t cred[256];
    size_t cpos = 0;

    uint8_t net_idx = 0x01;
    wsc_put_tlv(cred, &cpos, 0x1026, &net_idx, 1);

    size_t ssid_len = strlen(ssid);
    if (ssid_len > 32) ssid_len = 32;
    wsc_put_tlv(cred, &cpos, 0x1045, ssid, (uint16_t)ssid_len);

    bool is_open = (!enc || strcmp(enc, "none") == 0 || !key || !*key);
    uint8_t auth_be[2] = { 0x00, is_open ? 0x01 : 0x20 }; /* 0x0020 = WPA2PSK (Android WSC universal) */
    uint8_t encr_be[2] = { 0x00, is_open ? 0x01 : 0x08 }; /* 0x0008 = AES */
    wsc_put_tlv(cred, &cpos, 0x1003, auth_be, 2);
    wsc_put_tlv(cred, &cpos, 0x100F, encr_be, 2);

    size_t key_len = is_open ? 0 : strlen(key);
    if (key_len > 64) key_len = 64;
    wsc_put_tlv(cred, &cpos, 0x1027, key, (uint16_t)key_len);

    static const uint8_t bcast_mac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    wsc_put_tlv(cred, &cpos, 0x1020, bcast_mac, 6);

    /* Wrap inside 0x100E Credential container */
    uint8_t wsc[268];
    size_t wpos = 0;
    wsc_put_tlv(wsc, &wpos, 0x100E, cred, (uint16_t)cpos);

    /* NDEF Short Record: MB=1, ME=1, SR=1, TNF=0x02 (Media-type "application/vnd.wfa.wsc") */
    static const char k_mime[] = "application/vnd.wfa.wsc";
    size_t mime_len = sizeof(k_mime) - 1; /* 23 */
    uint8_t ndef[320];
    size_t npos = 0;
    ndef[npos++] = 0xD2;
    ndef[npos++] = (uint8_t)mime_len;
    ndef[npos++] = (uint8_t)wpos;
    memcpy(ndef + npos, k_mime, mime_len);
    npos += mime_len;
    memcpy(ndef + npos, wsc, wpos);
    npos += wpos;

    /* Type-2 Tag NDEF Message TLV (0x03) + Terminator (0xFE) */
    size_t tpos = 0;
    tlv_out[tpos++] = 0x03;
    if (npos < 0xFF) {
        tlv_out[tpos++] = (uint8_t)npos;
    } else {
        tlv_out[tpos++] = 0xFF;
        tlv_out[tpos++] = (uint8_t)(npos >> 8);
        tlv_out[tpos++] = (uint8_t)(npos & 0xFF);
    }
    memcpy(tlv_out + tpos, ndef, npos);
    tpos += npos;
    tlv_out[tpos++] = 0xFE;
    while (tpos & 0x0F)
        tlv_out[tpos++] = 0x00;
    return tpos;
}

static int cmd_nfc_set(bool enable, const char *ssid, const char *enc, const char *key) {
    char i2c_path[64];
    const char *i2c_dev = fm11_resolve_i2c_dev(i2c_path, sizeof(i2c_path));

    /* Wake FM11NT082C I2C interface via CSN GPIO (sysfs 498 on 5.15 / TLMM line 119 on 7.3+) pulse */
    fm11_gpio_set(FM11_CSN_GPIO, 1);
    usleep(30000);
    fm11_gpio_set(FM11_CSN_GPIO, 0);
    usleep(30000);

    int fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fm11_gpio_set(FM11_CSN_GPIO, 1);
        fm11_gpio_release();
        printf("{\"ok\":false,\"error\":\"open %s failed\"}\n", i2c_dev);
        return 1;
    }
    ioctl(fd, I2C_SLAVE, FM11_SLAVE_ADDR);
    ioctl(fd, I2C_TIMEOUT, 5);
    ioctl(fd, I2C_RETRIES, 2);

    uint8_t uid[9] = {0};
    int r_uid = fm11_ee_read(fd, 0x0000, uid, sizeof(uid));
    if (r_uid != 0) {
        /* Retry after 20ms wake */
        usleep(20000);
        r_uid = fm11_ee_read(fd, 0x0000, uid, sizeof(uid));
    }
    if (r_uid != 0) {
        close(fd);
        fm11_gpio_set(FM11_CSN_GPIO, 1);
        fm11_gpio_release();
        printf("{\"ok\":false,\"error\":\"NFC chip I2C read failed\"}\n");
        return 1;
    }

    if (enable) {
        /* Verify / initialize Type-2 Capability Container at Page 3 (0x000C) */
        uint8_t cc[4] = {0};
        if (fm11_ee_read(fd, 0x000C, cc, 4) == 0 && cc[0] != 0xE1) {
            static const uint8_t def_cc[4] = { 0xE1, 0x10, 0x6D, 0x00 };
            fm11_ee_write(fd, 0x000C, def_cc, 4);
        }

        uint8_t tlv[384];
        memset(tlv, 0, sizeof(tlv));
        size_t tlv_len = build_wfa_wsc_ndef_tlv(ssid, enc, key, tlv, sizeof(tlv));
        if (tlv_len == 0 || fm11_ee_write(fd, 0x0010, tlv, tlv_len) != 0) {
            close(fd);
            fm11_gpio_set(FM11_CSN_GPIO, 1);
            fm11_gpio_release();
            printf("{\"ok\":false,\"error\":\"NFC NDEF EEPROM write failed\"}\n");
            return 1;
        }

        /* Exit RF silence (0x03BF = 0x00) and reload FM11 RF state machine */
        fm11_write_reg(fd, 0x03BF, 0x00);
        fm11_write_reg(fd, 0xFFF4, 0x77);
        fm11_write_reg(fd, 0xFFE6, 0x55);
        usleep(40000);
        close(fd);
        /* Release I2C CSN high so external Android NFC RF field has unobstructed EEPROM access */
        fm11_gpio_set(FM11_CSN_GPIO, 1);
        fm11_gpio_release();
        printf("{\"ok\":true,\"enabled\":true,\"chip\":\"FM11\",\"uid0\":\"0x%02x\",\"ndef_bytes\":%zu}\n",
               uid[0], tlv_len);
        return 0;
    } else {
        /* Clear NDEF payload and enter RF silence (0x03BF = 0x20) so phones ignore the tag when off */
        static const uint8_t empty_tlv[16] = { 0x03, 0x00, 0xFE, 0x00 };
        fm11_ee_write(fd, 0x0010, empty_tlv, sizeof(empty_tlv));
        fm11_write_reg(fd, 0x03BF, 0x20);
        fm11_write_reg(fd, 0xFFF4, 0x77);
        fm11_write_reg(fd, 0xFFE6, 0x55);
        usleep(40000);
        close(fd);
        fm11_gpio_set(FM11_CSN_GPIO, 1);
        fm11_gpio_release();
        printf("{\"ok\":true,\"enabled\":false,\"chip\":\"FM11\",\"uid0\":\"0x%02x\"}\n", uid[0]);
        return 0;
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ambr|arm-ambr|ca-info|hst-info|lock-lte|unlock-lte|lock-nr|unlock-nr|set-imei|set-imei2|get-imei2|stream-neighbors|stream-signaling|nfc-set> ...\n", argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "ambr") == 0) {
        return cmd_ambr();
    } else if (strcmp(cmd, "arm-ambr") == 0) {
        return cmd_arm_ambr();
    } else if (strcmp(cmd, "disarm-ambr") == 0) {
        return cmd_disarm_ambr();
    } else if (strcmp(cmd, "ca-info") == 0) {
        bool dump_raw = (argc >= 3 && strcmp(argv[2], "--raw") == 0);
        return cmd_ca_info(dump_raw);
    } else if (strcmp(cmd, "hst-info") == 0) {
        return cmd_hst_info();
    } else if (strcmp(cmd, "lock-lte") == 0 && argc >= 4) {
        return cmd_cell_lock_lte(true, (uint16_t)strtoul(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10));
    } else if (strcmp(cmd, "unlock-lte") == 0) {
        return cmd_cell_lock_lte(false, 0, 0);
    } else if (strcmp(cmd, "lock-nr") == 0 && argc >= 4) {
        uint32_t scs  = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 10) : 0;
        uint32_t band = (argc >= 6) ? (uint32_t)strtoul(argv[5], NULL, 10) : 0;
        return cmd_cell_lock_nr(true, (uint16_t)strtoul(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10), scs, band);
    } else if (strcmp(cmd, "unlock-nr") == 0) {
        return cmd_cell_lock_nr(false, 0, 0, 0, 0);
    } else if (strcmp(cmd, "set-imei") == 0 && argc >= 3) {
        return cmd_set_imei_slot(1, argv[2]);
    } else if (strcmp(cmd, "set-imei2") == 0 && argc >= 3) {
        return cmd_set_imei_slot(2, argv[2]);
    } else if (strcmp(cmd, "get-imei2") == 0) {
        return cmd_get_imei2();
    } else if (strcmp(cmd, "probe-imei2") == 0) {
        /* Diagnostic: reproduce the stock DMS sub2 registration and Get IDs call. */
        char v[16] = {0};
        int subscription = imei2_probe(true, v, sizeof(v));
        printf("{\"picked_subscription\":%d,\"picked_imei\":\"%s\"}\n", subscription, v);
        return 0;
    } else if (strcmp(cmd, "get-voice-nv") == 0) {
        return cmd_voice_nv(false, false);
    } else if (strcmp(cmd, "set-voice-nv") == 0 && argc >= 3) {
        bool en = (strcmp(argv[2], "1") == 0 || strcmp(argv[2], "true") == 0 ||
                   strcmp(argv[2], "enable") == 0 || strcmp(argv[2], "on") == 0);
        return cmd_voice_nv(true, en);
    } else if ((strcmp(cmd, "efs-ls") == 0 || strcmp(cmd, "efs-get") == 0 || strcmp(cmd, "efs-put") == 0 || strcmp(cmd, "efs-rm") == 0) && argc >= 3) {
        return cmd_efs_tool(cmd, argv[2], (argc >= 4) ? argv[3] : NULL);
    } else if (strcmp(cmd, "nv-read") == 0 && argc >= 3) {
        return cmd_nv_tool("nv-read", (uint16_t)strtoul(argv[2], NULL, 0), 0);
    } else if (strcmp(cmd, "nv-write") == 0 && argc >= 4) {
        return cmd_nv_tool("nv-write", (uint16_t)strtoul(argv[2], NULL, 0), strtoull(argv[3], NULL, 0));
    } else if (strcmp(cmd, "stream-neighbors") == 0 && argc >= 5) {
        return cmd_stream_neighbors(argv[2], argv[3], atoi(argv[4]));
    } else if (strcmp(cmd, "stream-signaling") == 0 && argc >= 6) {
        const char *cap_id = (argc >= 7 && strcmp(argv[6], "-") != 0) ? argv[6] : NULL;
        const char *cap_mode = (argc >= 8) ? argv[7] : NULL;
        return cmd_stream_signaling_mode(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]), cap_id, cap_mode);
    } else if (strcmp(cmd, "nfc-set") == 0 && argc >= 3) {
        bool en = (strcmp(argv[2], "1") == 0 || strcmp(argv[2], "true") == 0);
        const char *ssid = (argc >= 4) ? argv[3] : "Mwrt_U60Pro";
        const char *enc  = (argc >= 5) ? argv[4] : "sae-mixed";
        const char *key  = (argc >= 6) ? argv[5] : "";
        return cmd_nfc_set(en, ssid, enc, key);
    } else if (strcmp(cmd, "run-direct") == 0 && argc >= 3) {
        /* Drop group to nogroup (65534) so fw4 fw_output (`meta skgid 65534 return`) bypasses Forward/Redir */
        if (setgid(65534) < 0) {}
        execvp(argv[2], &argv[2]);
        perror("execvp");
        return 127;
    }
    fprintf(stderr, "Invalid arguments for %s\n", cmd);
    return 1;
}
