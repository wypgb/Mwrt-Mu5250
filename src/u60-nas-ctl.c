// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-nas-ctl.c - Official libqmi-glib QRTR NAS Mode & Band Lock + Carrier Aggregation & WMS SMS helper
 *                 for U60 Pro (SDX75 / B31)
 *
 * Subcommands:
 *   u60-nas-ctl set-mode <auto|5g_4g|5g_sa|4g_only>
 *   u60-nas-ctl set-bands <lte_csv|default|keep> <nr_sa_csv|default|keep> <nr_nsa_csv|default|keep>
 *   u60-nas-ctl reset-all
 *   u60-nas-ctl set-plmn <auto|manual> [mcc] [mnc]
 *   u60-nas-ctl plmn-scan
 *   u60-nas-ctl plmn-name <mcc> <mnc>
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <libqmi-glib.h>
#include <libqrtr-glib.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

/* Exact factory B31 default band lists captured from U60 Pro SDX75 */
static const int k_default_lte_bands[] = {
    1, 2, 3, 4, 5, 7, 8, 18, 19, 20, 26, 28, 29, 32, 34, 38, 39, 40, 41, 42, 43, 48, 66, 71, 0
};
static const int k_default_nr_bands[] = {
    1, 2, 3, 5, 7, 8, 18, 20, 26, 28, 29, 38, 40, 41, 48, 66, 71, 75, 77, 78, 79, 0
};

typedef struct {
    GMainLoop *loop;
    QrtrBus *bus;
    QrtrNode *node;
    QmiDevice *dev;
    QmiClientNas *nas;
    int argc;
    char **argv;
    int exit_code;
    bool scan_retried;
    unsigned expected_mode_mask;
    gint64 mode_read_deadline;
} NasCtx;

static void set_bit512(guint64 m[8], int band) {
    if (band < 1 || band > 512) return;
    int idx = (band - 1) / 64;
    int bit = (band - 1) % 64;
    m[idx] |= ((guint64)1ULL << bit);
}

static bool parse_band_spec(const char *spec, const int *defaults, guint64 out[8], bool *out_apply) {
    memset(out, 0, sizeof(guint64) * 8);
    if (!spec || strcmp(spec, "keep") == 0 || strcmp(spec, "-") == 0) {
        *out_apply = false;
        return true;
    }
    *out_apply = true;
    if (strcmp(spec, "default") == 0 || strcmp(spec, "all") == 0) {
        for (int i = 0; defaults[i] != 0; i++)
            set_bit512(out, defaults[i]);
        return true;
    }
    const char *p = spec;
    int count = 0;
    while (*p) {
        while (*p && (*p == ',' || *p == ' ' || *p == 'B' || *p == 'b' || *p == 'n' || *p == 'N'))
            p++;
        if (!*p) break;
        if (!isdigit((unsigned char)*p)) return false;
        char *end = NULL;
        long b = strtol(p, &end, 10);
        if (b >= 1 && b <= 512) {
            set_bit512(out, (int)b);
            count++;
        }
        p = end;
    }
    return count > 0;
}

static void on_nas_cid_released(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    qmi_device_release_client_finish(QMI_DEVICE(src), res, NULL);
    g_main_loop_quit(ctx->loop);
}

static void finish(NasCtx *ctx, int code) {
    ctx->exit_code = code;
    if (ctx->nas && ctx->dev) {
        QmiClient *c = QMI_CLIENT(ctx->nas);
        ctx->nas = NULL;
        qmi_device_release_client(ctx->dev, c, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID,
                                  2, NULL, on_nas_cid_released, ctx);
        g_object_unref(c);
        return;
    }
    g_main_loop_quit(ctx->loop);
}

static void json_print_escaped(const char *s) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') { putchar('\\'); putchar(*p); }
        else if (*p == '\n') { putchar('\\'); putchar('n'); }
        else if (*p == '\t') { putchar('\\'); putchar('t'); }
        else if (*p >= 0x20) putchar(*p);
    }
    putchar('"');
}

static void append_utf8_cp(GString *gs, uint32_t cp) {
    if (cp == 0 || cp == 0x0d || cp == 0x0a) return;
    if (cp < 0x80) {
        g_string_append_c(gs, (char)cp);
    } else if (cp < 0x800) {
        g_string_append_c(gs, (char)(0xC0 | (cp >> 6)));
        g_string_append_c(gs, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        g_string_append_c(gs, (char)(0xE0 | (cp >> 12)));
        g_string_append_c(gs, (char)(0x80 | ((cp >> 6) & 0x3F)));
        g_string_append_c(gs, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        g_string_append_c(gs, (char)(0xF0 | (cp >> 18)));
        g_string_append_c(gs, (char)(0x80 | ((cp >> 12) & 0x3F)));
        g_string_append_c(gs, (char)(0x80 | ((cp >> 6) & 0x3F)));
        g_string_append_c(gs, (char)(0x80 | (cp & 0x3F)));
    }
}

static char *decode_bytes_text(const uint8_t *b, size_t len, uint8_t enc, uint8_t spare_bits, bool default_be) {
    if (!b || len == 0) return g_strdup("");
    GString *gs = g_string_new("");

    if (enc == 1 /* UNICODE / UCS-2 */ && len >= 2) {
        size_t off = 0;
        bool big_endian = default_be;
        if (b[0] == 0x80 && len >= 3) {
            off = 1;
            big_endian = true;
        } else if (b[0] == 0xFE && b[1] == 0xFF) {
            off = 2;
            big_endian = true;
        } else if (b[0] == 0xFF && b[1] == 0xFE) {
            off = 2;
            big_endian = false;
        } else {
            /* Check ASCII zero-byte positions or CJK range (0x4E00..0x9FFF) to verify endianness */
            int be_score = 0, le_score = 0;
            for (size_t i = 0; i + 1 < len; i += 2) {
                if (b[i] == 0xFF && b[i + 1] == 0xFF) break;
                if (b[i] == 0x00 && b[i + 1] == 0x00) break;
                if (b[i] == 0x00 && b[i + 1] >= 0x20 && b[i + 1] < 0x7F) be_score += 3;
                if (b[i + 1] == 0x00 && b[i] >= 0x20 && b[i] < 0x7F) le_score += 3;
                uint16_t cp_be = ((uint16_t)b[i] << 8) | b[i + 1];
                uint16_t cp_le = ((uint16_t)b[i + 1] << 8) | b[i];
                if (cp_be >= 0x4E00 && cp_be <= 0x9FFF) be_score += 2;
                if (cp_le >= 0x4E00 && cp_le <= 0x9FFF) le_score += 2;
            }
            if (be_score > le_score) big_endian = true;
            else if (le_score > be_score) big_endian = false;
        }
        for (size_t i = off; i + 1 < len; i += 2) {
            uint16_t cp = big_endian ? (((uint16_t)b[i] << 8) | b[i + 1])
                                     : (((uint16_t)b[i + 1] << 8) | b[i]);
            if (cp == 0xFFFF || cp == 0x0000) break;
            if (cp >= 0xD800 && cp <= 0xDBFF && (i + 3) < len) {
                uint16_t lo = big_endian ? (((uint16_t)b[i + 2] << 8) | b[i + 3])
                                         : (((uint16_t)b[i + 3] << 8) | b[i + 2]);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    uint32_t full = 0x10000U + (((uint32_t)(cp - 0xD800) << 10) | (uint32_t)(lo - 0xDC00));
                    append_utf8_cp(gs, full);
                    i += 2;
                    continue;
                }
            }
            append_utf8_cp(gs, cp);
        }
    } else if (enc == 2 /* GSM 7-bit packed */) {
        static const char *const gsm7_ascii[128] = {
            "@","£","$","¥","è","é","ù","ì","ò","Ç"," ","Ø","ø"," ","Å","å",
            "Δ","_","Φ","Γ","Λ","Ω","Π","Ψ","Σ","Θ","Ξ"," ","Æ","æ","ß","É",
            " ","!","\"","#","¤","%","&","'","(",")","*","+",",","-",".","/",
            "0","1","2","3","4","5","6","7","8","9",":",";","<","=",">","?",
            "¡","A","B","C","D","E","F","G","H","I","J","K","L","M","N","O",
            "P","Q","R","S","T","U","V","W","X","Y","Z","Ä","Ö","Ñ","Ü","§",
            "¿","a","b","c","d","e","f","g","h","i","j","k","l","m","n","o",
            "p","q","r","s","t","u","v","w","x","y","z","ä","ö","ñ","ü","à"
        };
        size_t total_bits = len * 8;
        if (spare_bits > 0 && spare_bits < 8 && total_bits >= spare_bits)
            total_bits -= spare_bits;
        size_t septets = total_bits / 7;
        for (size_t s = 0; s < septets; s++) {
            size_t bit_pos = s * 7;
            size_t byte_idx = bit_pos >> 3;
            size_t bit_off = bit_pos & 7;
            if (byte_idx >= len) break;
            uint8_t v = (uint8_t)(b[byte_idx] >> bit_off);
            if (bit_off > 1 && (byte_idx + 1) < len)
                v |= (uint8_t)(b[byte_idx + 1] << (8 - bit_off));
            v &= 0x7f;
            if (s == septets - 1 && v == 0x0d) break;
            g_string_append(gs, gsm7_ascii[v]);
        }
    } else {
        /* 0 = ASCII7 / SIM SPN (handle 0x80 UCS-2 prefix as well) */
        if (len >= 3 && b[0] == 0x80) {
            g_string_free(gs, TRUE);
            return decode_bytes_text(b + 1, len - 1, 1, 0, true);
        }
        /* Note: In QMI 0x0039 TLV 0x14 (NITZ), encoding=0 means GSM 7-bit packed per 3GPP TS 24.008 §10.5.3.5a,
         * EXCEPT in 0x0044 TLV 0x10 where encoding=0 means unpacked ASCII! Distinguish printable ASCII vs GSM7. */
        bool all_printable_ascii = true;
        for (size_t i = 0; i < len; i++) {
            if (b[i] == 0x00 || b[i] == 0xFF) break;
            if (b[i] < 0x20 || b[i] >= 0x7F) { all_printable_ascii = false; break; }
        }
        if (!all_printable_ascii && default_be) {
            g_string_free(gs, TRUE);
            return decode_bytes_text(b, len, 2, spare_bits, true);
        }
        for (size_t i = 0; i < len; i++) {
            if (b[i] == 0 || b[i] == 0xFF) break;
            if (b[i] >= 0x20 && b[i] < 0x7F)
                g_string_append_c(gs, (char)b[i]);
        }
    }

    char *raw = g_string_free(gs, FALSE);
    return g_strstrip(raw);
}

static int qrtr_find_svc_port(int sock, uint32_t svc_id, uint32_t *out_node, uint32_t *out_port) {
    struct sockaddr_qrtr sq;
    socklen_t slen = sizeof(sq);
    if (getsockname(sock, (struct sockaddr *)&sq, &slen) < 0) return -1;

    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = svc_id;

    struct sockaddr_qrtr ctrl = { .sq_family = AF_QIPCRTR, .sq_node = sq.sq_node, .sq_port = QRTR_PORT_CTRL };
    if (sendto(sock, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) return -1;

    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    gint64 end = g_get_monotonic_time() + 1200000;
    gint64 remaining;
    while ((remaining = end - g_get_monotonic_time()) > 0 && poll(&pfd, 1, (int)((remaining + 999) / 1000)) > 0) {
        struct qrtr_ctrl_pkt rsp;
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(sock, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &flen);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (rsp.cmd == QRTR_TYPE_NEW_SERVER) {
            if (rsp.server.service == 0 && rsp.server.node == 0 && rsp.server.port == 0) break;
            if (svc_id == QMI_SERVICE_UIM && (rsp.server.node != 3 || (rsp.server.instance >> 8) != 0)) continue;
            if (rsp.server.service == svc_id) {
                *out_node = rsp.server.node;
                *out_port = rsp.server.port;
                return 0;
            }
        }
    }
    return -1;
}

static int qrtr_find_nas_port(int sock, uint32_t *out_node, uint32_t *out_port) {
    return qrtr_find_svc_port(sock, 3 /* QMI_SERVICE_NAS */, out_node, out_port);
}

static ssize_t qrtr_qmi_sync_to(int sock, uint32_t node, uint32_t port, uint16_t txn, uint16_t msg_id,
                                const uint8_t *tlvs, uint16_t tlv_len, uint8_t *rbuf, size_t rcap, int timeout_ms)
{
    uint8_t sbuf[512];
    if (7 + (size_t)tlv_len > sizeof(sbuf)) return -1;
    sbuf[0] = 0x00;
    sbuf[1] = (uint8_t)(txn & 0xFF);
    sbuf[2] = (uint8_t)(txn >> 8);
    sbuf[3] = (uint8_t)(msg_id & 0xFF);
    sbuf[4] = (uint8_t)(msg_id >> 8);
    sbuf[5] = (uint8_t)(tlv_len & 0xFF);
    sbuf[6] = (uint8_t)(tlv_len >> 8);
    if (tlv_len > 0 && tlvs) memcpy(sbuf + 7, tlvs, tlv_len);

    struct sockaddr_qrtr dst = { .sq_family = AF_QIPCRTR, .sq_node = node, .sq_port = port };
    if (sendto(sock, sbuf, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) return -1;

    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    gint64 deadline_us = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
    for (;;) {
        gint64 rem_us = deadline_us - g_get_monotonic_time();
        if (rem_us <= 0) break;
        int wait_ms = (int)((rem_us + 999) / 1000);
        int pr = poll(&pfd, 1, wait_ms);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            break;
        }
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(sock, rbuf, rcap, 0, (struct sockaddr *)&from, &flen);
        if (n < 7 || from.sq_port == QRTR_PORT_CTRL) continue;
        uint8_t flags = rbuf[0];
        uint16_t rtxn = (uint16_t)rbuf[1] | ((uint16_t)rbuf[2] << 8);
        uint16_t rmsg = (uint16_t)rbuf[3] | ((uint16_t)rbuf[4] << 8);
        if ((flags & 0x02) && rtxn == txn && rmsg == msg_id)
            return n;
    }
    return -1;
}

static ssize_t qrtr_qmi_sync(int sock, uint32_t node, uint32_t port, uint16_t txn, uint16_t msg_id,
                             const uint8_t *tlvs, uint16_t tlv_len, uint8_t *rbuf, size_t rcap)
{
    return qrtr_qmi_sync_to(sock, node, port, txn, msg_id, tlvs, tlv_len, rbuf, rcap, 1500);
}

static uint16_t qmi_resp_error(const uint8_t *rbuf, ssize_t n) {
    if (n < 14) return 0xFFFF;
    uint16_t rlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
    size_t end = 7 + (size_t)rlen;
    if (end > (size_t)n) end = (size_t)n;
    size_t pos = 7;
    while (pos + 3 <= end) {
        uint8_t t = rbuf[pos];
        uint16_t l = (uint16_t)rbuf[pos + 1] | ((uint16_t)rbuf[pos + 2] << 8);
        if (pos + 3 + l > end) break;
        if (t == 0x02 && l >= 4) {
            uint16_t res = (uint16_t)rbuf[pos + 3] | ((uint16_t)rbuf[pos + 4] << 8);
            uint16_t err = (uint16_t)rbuf[pos + 5] | ((uint16_t)rbuf[pos + 6] << 8);
            return (res == 0) ? 0 : (err ? err : 0xFFFE);
        }
        pos += 3 + l;
    }
    return 0xFFFD;
}

/* Read the three telemetry EFs on the selected GW session. qmicli's
 * read-transparent action always selects primary on older OpenWrt builds. */
static int read_uim_ef(const char *session, const char *name) {
    uint16_t file;
    if (!strcmp(name, "iccid")) file = 0x2fe2;
    else if (!strcmp(name, "imsi")) file = 0x6f07;
    else if (!strcmp(name, "spn")) file = 0x6f46;
    else return 1;
    if (strcmp(session, "external") && strcmp(session, "internal")) return 1;
    uint8_t path_len = file == 0x2fe2 ? 2 : 4;
    uint8_t req[22] = { 1, 2, 0, !strcmp(session, "internal") ? 2 : 0, 0,
                        2, (uint8_t)(3 + path_len), 0, (uint8_t)(file & 255), (uint8_t)(file >> 8), path_len,
                        0x00, 0x3f, 0xff, 0x7f };
    size_t off = 11 + path_len;
    memcpy(req + off, (uint8_t[]){3, 4, 0, 0, 0, 0, 0}, 7);
    uint32_t node = 0, port = 0;
    uint8_t reply[512];
    int sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (sock < 0) return 1;
    ssize_t n = -1;
    if (qrtr_find_svc_port(sock, QMI_SERVICE_UIM, &node, &port) == 0)
        n = qrtr_qmi_sync(sock, node, port, 1, 0x0020, req, (uint16_t)(off + 7), reply, sizeof(reply));
    close(sock);
    if (qmi_resp_error(reply, n) || n != 7 + (reply[5] | (reply[6] << 8))) return 1;
    for (size_t pos = 7; pos + 3 <= (size_t)n;) {
        unsigned tag = reply[pos], len = reply[pos + 1] | ((unsigned)reply[pos + 2] << 8);
        pos += 3;
        if (pos + len > (size_t)n) break;
        if (tag == 0x11 && len > 2 && len == 2u + (reply[pos] | ((unsigned)reply[pos + 1] << 8))) {
            for (size_t i = 2; i < len; i++) printf("%02x", reply[pos + i]);
            putchar('\n');
            return 0;
        }
        pos += len;
    }
    return 1;
}

/* -------------------- Native QMI WMS (Service 5) SMS Engine -------------------- */
static int run_wms_command(int argc, char **argv) {
    int sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (sock < 0) {
        printf("{\"ok\":false,\"error\":\"socket AF_QIPCRTR failed\"}\n");
        return 1;
    }
    uint32_t node = 0, port = 0;
    if (qrtr_find_svc_port(sock, 5 /* QMI_SERVICE_WMS */, &node, &port) < 0) {
        close(sock);
        printf("{\"ok\":false,\"error\":\"QMI WMS service not found\"}\n");
        return 1;
    }

    const char *cmd = argv[1];
    uint8_t rbuf[4096];
    uint16_t txn = 1;

    if (strcmp(cmd, "sms-init") == 0) {
        /* Arm incoming 3GPP SMS routes:
         * Classes 0, 1, 3, 4(NONE) -> NV (0x01), STORE_AND_NOTIFY (0x01)
         * Class 2 (SIM-specific)   -> UIM (0x00), STORE_AND_NOTIFY (0x01) */
        uint8_t set_routes[] = {
            0x01, 22, 0x00,
            0x05, 0x00, /* uint16_t route count = 5 */
            0x00, 0x00, 0x01, 0x01,
            0x00, 0x01, 0x01, 0x01,
            0x00, 0x02, 0x00, 0x01,
            0x00, 0x03, 0x01, 0x01,
            0x00, 0x04, 0x01, 0x01,
            0x10, 0x01, 0x00, 0x01
        };
        ssize_t n = qrtr_qmi_sync(sock, node, port, txn++, 0x0032, set_routes, sizeof(set_routes), rbuf, sizeof(rbuf));
        uint16_t err = qmi_resp_error(rbuf, n);
        close(sock);
        printf("{\"ok\":%s,\"qmi_error\":%u}\n", (err == 0) ? "true" : "false", err);
        return (err == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "sms-list-raw") == 0) {
        /* Also ensure routes are armed whenever listing messages (fast, idempotent <2ms) */
        uint8_t set_routes[] = {
            0x01, 22, 0x00,
            0x05, 0x00,
            0x00, 0x00, 0x01, 0x01,
            0x00, 0x01, 0x01, 0x01,
            0x00, 0x02, 0x00, 0x01,
            0x00, 0x03, 0x01, 0x01,
            0x00, 0x04, 0x01, 0x01,
            0x10, 0x01, 0x00, 0x01
        };
        qrtr_qmi_sync(sock, node, port, txn++, 0x0032, set_routes, sizeof(set_routes), rbuf, sizeof(rbuf));

        printf("{\"ok\":true,\"items\":[");
        bool first = true;
        for (int si = 0; si < 2; si++) {
            uint8_t st_val = (uint8_t)si; /* 0 = uim, 1 = nv */
            const char *st_name = (si == 0) ? "uim" : "nv";
            uint8_t lreq[] = { 0x01, 0x01, 0x00, st_val, 0x11, 0x01, 0x00, 0x01 /* mode=GW */ };
            ssize_t nl = qrtr_qmi_sync(sock, node, port, txn++, 0x0031, lreq, sizeof(lreq), rbuf, sizeof(rbuf));
            if (qmi_resp_error(rbuf, nl) != 0) continue;

            uint32_t indices[256];
            uint8_t tags[256];
            uint32_t cnt = 0;
            uint16_t rlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
            size_t end = 7 + (size_t)rlen;
            if (end > (size_t)nl) end = (size_t)nl;
            size_t pos = 7;
            while (pos + 3 <= end) {
                uint8_t t = rbuf[pos];
                uint16_t l = (uint16_t)rbuf[pos + 1] | ((uint16_t)rbuf[pos + 2] << 8);
                const uint8_t *v = rbuf + pos + 3;
                if (pos + 3 + l > end) break;
                if (t == 0x01 && l >= 4) {
                    uint32_t n_msg = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
                                     ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
                    for (uint32_t i = 0; i < n_msg && 4 + (i + 1) * 5 <= l && cnt < 256; i++) {
                        const uint8_t *e = v + 4 + i * 5;
                        indices[cnt] = (uint32_t)e[0] | ((uint32_t)e[1] << 8) |
                                       ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
                        tags[cnt] = e[4];
                        cnt++;
                    }
                }
                pos += 3 + l;
            }

            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t idx = indices[i];
                uint8_t rreq[] = {
                    0x01, 0x05, 0x00, st_val,
                    (uint8_t)(idx & 0xFF), (uint8_t)((idx >> 8) & 0xFF),
                    (uint8_t)((idx >> 16) & 0xFF), (uint8_t)((idx >> 24) & 0xFF),
                    0x10, 0x01, 0x00, 0x01 /* mode=GW */
                };
                ssize_t nr = qrtr_qmi_sync(sock, node, port, txn++, 0x0022, rreq, sizeof(rreq), rbuf, sizeof(rbuf));
                if (qmi_resp_error(rbuf, nr) != 0) continue;

                uint16_t rrlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
                size_t rend = 7 + (size_t)rrlen;
                if (rend > (size_t)nr) rend = (size_t)nr;
                size_t rpos = 7;
                while (rpos + 3 <= rend) {
                    uint8_t t = rbuf[rpos];
                    uint16_t l = (uint16_t)rbuf[rpos + 1] | ((uint16_t)rbuf[rpos + 2] << 8);
                    const uint8_t *v = rbuf + rpos + 3;
                    if (rpos + 3 + l > rend) break;
                    if (t == 0x01 && l >= 4) {
                        uint8_t rtag = v[0];
                        uint8_t rfmt = v[1];
                        uint16_t plen = (uint16_t)v[2] | ((uint16_t)v[3] << 8);
                        if (4 + (size_t)plen <= l && plen > 0) {
                            if (!first) putchar(',');
                            first = false;
                            printf("{\"storage\":\"%s\",\"index\":%u,\"tag\":%u,\"format\":%u,\"pdu\":\"",
                                   st_name, idx, (unsigned)rtag, (unsigned)rfmt);
                            for (uint16_t k = 0; k < plen; k++)
                                printf("%02X", v[4 + k]);
                            printf("\"}");
                            (void)tags[i];
                        }
                    }
                    rpos += 3 + l;
                }
            }
        }
        printf("]}\n");
        close(sock);
        return 0;
    }

    if (strcmp(cmd, "sms-delete") == 0 && argc >= 4) {
        uint8_t st_val = (strcmp(argv[2], "uim") == 0) ? 0x00 : 0x01;
        uint32_t idx = (uint32_t)strtoul(argv[3], NULL, 10);
        uint8_t dreq[] = {
            0x01, 0x01, 0x00, st_val,
            0x10, 0x04, 0x00,
            (uint8_t)(idx & 0xFF), (uint8_t)((idx >> 8) & 0xFF),
            (uint8_t)((idx >> 16) & 0xFF), (uint8_t)((idx >> 24) & 0xFF),
            0x12, 0x01, 0x00, 0x01 /* mode=GW */
        };
        ssize_t n = qrtr_qmi_sync(sock, node, port, txn++, 0x0024, dreq, sizeof(dreq), rbuf, sizeof(rbuf));
        uint16_t err = qmi_resp_error(rbuf, n);
        close(sock);
        printf("{\"ok\":%s,\"qmi_error\":%u}\n", (err == 0) ? "true" : "false", err);
        return (err == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "sms-send-raw") == 0 && argc >= 3) {
        const char *hex = argv[2];
        size_t hlen = strlen(hex);
        uint8_t pdu[260];
        size_t plen = 0;
        for (size_t i = 0; i + 1 < hlen && plen < sizeof(pdu) - 16; i += 2) {
            unsigned int byte_v = 0;
            if (sscanf(hex + i, "%2x", &byte_v) == 1)
                pdu[plen++] = (uint8_t)byte_v;
        }
        if (plen < 6) {
            close(sock);
            printf("{\"ok\":false,\"error\":\"invalid PDU\"}\n");
            return 1;
        }

        /* Attempt 1: Send PDU as-is (with 0x00 default SMSC so MPSS fills USIM EF_SMSP) */
        uint8_t sreq[300];
        uint16_t tlv1_len = (uint16_t)(3 + plen);
        sreq[0] = 0x01;
        sreq[1] = (uint8_t)(tlv1_len & 0xFF);
        sreq[2] = (uint8_t)(tlv1_len >> 8);
        sreq[3] = 0x06; /* WMS_MESSAGE_FORMAT_GW_PP */
        sreq[4] = (uint8_t)(plen & 0xFF);
        sreq[5] = (uint8_t)(plen >> 8);
        memcpy(sreq + 6, pdu, plen);

        ssize_t n = qrtr_qmi_sync_to(sock, node, port, txn++, 0x0020, sreq, (uint16_t)(3 + tlv1_len), rbuf, sizeof(rbuf), 25000);
        uint16_t err = qmi_resp_error(rbuf, n);

        /* Attempt 2: If PDU started with 0x00 (empty SMSC) and failed (e.g. SMSoIP RP-DATA requires explicit SMSC),
         * read live USIM SMSC via 0x0034, encode 3GPP BCD SMSC header, and retry! */
        if (err != 0 && pdu[0] == 0x00) {
            ssize_t ns = qrtr_qmi_sync(sock, node, port, txn++, 0x0034, NULL, 0, rbuf, sizeof(rbuf));
            if (qmi_resp_error(rbuf, ns) == 0) {
                uint16_t srlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
                size_t send_end = 7 + (size_t)srlen;
                if (send_end > (size_t)ns) send_end = (size_t)ns;
                size_t spos = 7;
                char smsc_digits[32] = {0};
                int dcnt = 0;
                bool intl = false;
                while (spos + 3 <= send_end) {
                    uint8_t t = rbuf[spos];
                    uint16_t l = (uint16_t)rbuf[spos + 1] | ((uint16_t)rbuf[spos + 2] << 8);
                    const uint8_t *v = rbuf + spos + 3;
                    if (spos + 3 + l > send_end) break;
                    if (t == 0x01 && l >= 5) {
                        uint8_t slen = v[3];
                        for (uint8_t k = 0; k < slen && (4 + k) < l && dcnt < 28; k++) {
                            char c = (char)v[4 + k];
                            if (c == '+') intl = true;
                            else if (c >= '0' && c <= '9') smsc_digits[dcnt++] = c;
                        }
                    }
                    spos += 3 + l;
                }
                if (dcnt >= 5) {
                    uint8_t pdu2[280];
                    int bcd_bytes = (dcnt + 1) / 2;
                    pdu2[0] = (uint8_t)(1 + bcd_bytes);
                    pdu2[1] = intl ? 0x91 : 0x81;
                    for (int b = 0; b < bcd_bytes; b++) {
                        uint8_t lo = (uint8_t)(smsc_digits[b * 2] - '0');
                        uint8_t hi = (b * 2 + 1 < dcnt) ? (uint8_t)(smsc_digits[b * 2 + 1] - '0') : 0x0F;
                        pdu2[2 + b] = (uint8_t)((hi << 4) | lo);
                    }
                    size_t plen2 = (size_t)(2 + bcd_bytes) + (plen - 1);
                    memcpy(pdu2 + 2 + bcd_bytes, pdu + 1, plen - 1);

                    tlv1_len = (uint16_t)(3 + plen2);
                    sreq[0] = 0x01;
                    sreq[1] = (uint8_t)(tlv1_len & 0xFF);
                    sreq[2] = (uint8_t)(tlv1_len >> 8);
                    sreq[3] = 0x06;
                    sreq[4] = (uint8_t)(plen2 & 0xFF);
                    sreq[5] = (uint8_t)(plen2 >> 8);
                    memcpy(sreq + 6, pdu2, plen2);
                    n = qrtr_qmi_sync_to(sock, node, port, txn++, 0x0020, sreq, (uint16_t)(3 + tlv1_len), rbuf, sizeof(rbuf), 25000);
                    err = qmi_resp_error(rbuf, n);
                }
            }
        }

        close(sock);
        printf("{\"ok\":%s,\"qmi_error\":%u}\n", (err == 0) ? "true" : "false", err);
        return (err == 0) ? 0 : 1;
    }

    close(sock);
    printf("{\"ok\":false,\"error\":\"unknown wms command\"}\n");
    return 1;
}

static void set_str(char **dst, char *owned_val) {
    if (!owned_val) return;
    if (*owned_val == '\0') { g_free(owned_val); return; }
    g_free(*dst);
    *dst = owned_val;
}

static int run_raw_operator_name(const char *mcc_s, const char *mnc_s) {
    int sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (sock < 0) {
        printf("{\"ok\":false,\"error\":\"socket AF_QIPCRTR failed\"}\n");
        return 1;
    }
    uint32_t node = 0, port = 0;
    if (qrtr_find_nas_port(sock, &node, &port) < 0) {
        close(sock);
        printf("{\"ok\":false,\"error\":\"QMI NAS service not found\"}\n");
        return 1;
    }

    char *spn        = g_strdup("");
    char *nitz_long  = g_strdup("");
    char *nitz_short = g_strdup("");
    char *pnn_long   = g_strdup("");
    char *pnn_short  = g_strdup("");
    char *ons        = g_strdup("");
    char *eons_long  = g_strdup("");
    char *eons_short = g_strdup("");
    char *zh_long    = g_strdup("");
    char *zh_short   = g_strdup("");
    uint8_t spn_cond = 0;
    bool has_spn_cond = false;
    bool show_spn = false, show_plmn = false;
    const char *src_str = "unknown";

    uint8_t rbuf[4096];

    /* 1. QMI_NAS_GET_OPERATOR_NAME_DATA (0x0039): Live OTA 5GMM/EMM NITZ (UE-Logo) + PNN + SPN */
    ssize_t n39 = qrtr_qmi_sync(sock, node, port, 1, 0x0039, NULL, 0, rbuf, sizeof(rbuf));
    if (n39 >= 7) {
        uint16_t rlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
        size_t end = 7 + (size_t)rlen;
        if (end > (size_t)n39) end = (size_t)n39;
        size_t pos = 7;
        while (pos + 3 <= end) {
            uint8_t t = rbuf[pos];
            uint16_t l = (uint16_t)rbuf[pos + 1] | ((uint16_t)rbuf[pos + 2] << 8);
            const uint8_t *v = rbuf + pos + 3;
            if (pos + 3 + l > end) break;

            if (t == 0x10 && l >= 2) {
                /* Service Provider Name: [display_cond(1), spn_len(1), spn...] */
                spn_cond = v[0];
                has_spn_cond = true;
                uint8_t sl = v[1];
                if (2 + (size_t)sl <= l && sl > 0)
                    set_str(&spn, decode_bytes_text(v + 2, sl, 0, 0, false));
            } else if (t == 0x17 && l >= 2) {
                /* Unicode Service Provider Name: [display_cond(1), u16_words(1), u16_le...] */
                spn_cond = v[0];
                has_spn_cond = true;
                size_t bcnt = (size_t)v[1] * 2;
                if (2 + bcnt <= l && bcnt > 0)
                    set_str(&spn, decode_bytes_text(v + 2, bcnt, 1, 0, false));
            } else if (t == 0x12 && l >= 6 && v[0] >= 1) {
                /* USIM EF_PNN (0x6FC5): [cnt(1), enc(1), ci(1), lsp(1), ssp(1), llen(1), lbytes..., slen(1), sbytes...] */
                uint8_t enc = v[1], lsp = v[3], ssp = v[4], ll = v[5];
                if (6 + (size_t)ll <= l) {
                    if (ll > 0) set_str(&pnn_long, decode_bytes_text(v + 6, ll, enc, lsp, true));
                    size_t so = 6 + (size_t)ll;
                    if (so + 1 <= l) {
                        uint8_t sl = v[so];
                        if (so + 1 + (size_t)sl <= l && sl > 0)
                            set_str(&pnn_short, decode_bytes_text(v + so + 1, sl, enc, ssp, true));
                    }
                }
            } else if (t == 0x13 && l >= 1) {
                /* Operator String Name (EF_ONS) */
                set_str(&ons, decode_bytes_text(v, l, 0, 0, false));
            } else if (t == 0x14 && l >= 5) {
                /* Live OTA NITZ Information (5GMM 0x54 Configuration Update Command / 0x42 Registration Accept):
                 * [enc(1), ci(1), lsp(1), ssp(1), llen(1), lbytes..., slen(1), sbytes...]
                 * In 0x0039 TLV 0x14, enc=0 is GSM7 and enc=1 is 3GPP UCS-2 Big-Endian! */
                uint8_t enc = v[0], lsp = v[2], ssp = v[3], ll = v[4];
                uint8_t dec_enc = (enc == 0) ? 2 : enc;
                if (5 + (size_t)ll <= l) {
                    if (ll > 0) set_str(&nitz_long, decode_bytes_text(v + 5, ll, dec_enc, lsp, true));
                    size_t so = 5 + (size_t)ll;
                    if (so + 1 <= l) {
                        uint8_t sl = v[so];
                        if (so + 1 + (size_t)sl <= l && sl > 0)
                            set_str(&nitz_short, decode_bytes_text(v + so + 1, sl, dec_enc, ssp, true));
                    }
                }
            }
            pos += 3 + l;
        }
    }

    /* 2. QMI_NAS_GET_PLMN_NAME (0x0044): EONS + Localized UTF-16LE PLMN Name (zh-simp / zh-trad) */
    if (mcc_s && *mcc_s && mnc_s && *mnc_s) {
        uint16_t mcc = (uint16_t)strtoul(mcc_s, NULL, 10);
        uint16_t mnc = (uint16_t)strtoul(mnc_s, NULL, 10);
        uint8_t pcs = (strlen(mnc_s) == 3) ? 1 : 0;
        uint8_t tlv44[] = {
            0x01, 0x04, 0x00, (uint8_t)(mcc & 0xFF), (uint8_t)(mcc >> 8), (uint8_t)(mnc & 0xFF), (uint8_t)(mnc >> 8),
            0x10, 0x01, 0x00, 0x01, /* suppress_sim_error = TRUE */
            0x11, 0x01, 0x00, pcs,  /* mnc_pcs_digit_include_status */
            0x12, 0x01, 0x00, 0x01, /* always_send_plmn_name = TRUE */
            0x13, 0x01, 0x00, 0x01  /* send_all_information = TRUE */
        };
        ssize_t n44 = qrtr_qmi_sync(sock, node, port, 2, 0x0044, tlv44, sizeof(tlv44), rbuf, sizeof(rbuf));
        if (n44 >= 7) {
            uint16_t rlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
            size_t end = 7 + (size_t)rlen;
            if (end > (size_t)n44) end = (size_t)n44;
            size_t pos = 7;
            while (pos + 3 <= end) {
                uint8_t t = rbuf[pos];
                uint16_t l = (uint16_t)rbuf[pos + 1] | ((uint16_t)rbuf[pos + 2] << 8);
                const uint8_t *v = rbuf + pos + 3;
                if (pos + 3 + l > end) break;

                if (t == 0x10 && l >= 6) {
                    /* 3GPP EONS PLMN Name: [spn_enc, spn_len, spn..., s_enc, s_ci, s_sp, s_len, s..., l_enc, l_ci, l_sp, l_len, l...] */
                    size_t o = 0;
                    uint8_t se = v[o++], sl = v[o++];
                    if (o + sl <= l) {
                        if (*spn == '\0' && sl > 0)
                            set_str(&spn, decode_bytes_text(v + o, sl, se, 0, false));
                        o += sl;
                    }
                    if (o + 4 <= l) {
                        uint8_t she = v[o], shsp = v[o + 2], shl = v[o + 3];
                        o += 4;
                        if (o + shl <= l) {
                            if (shl > 0) set_str(&eons_short, decode_bytes_text(v + o, shl, she, shsp, false));
                            o += shl;
                        }
                    }
                    if (o + 4 <= l) {
                        uint8_t lge = v[o], lgsp = v[o + 2], lgl = v[o + 3];
                        o += 4;
                        if (o + lgl <= l && lgl > 0)
                            set_str(&eons_long, decode_bytes_text(v + o, lgl, lge, lgsp, false));
                    }
                } else if (t == 0x13 && l >= 7) {
                    /* PLMN Name With Language Id: [cnt, (short_u16_len, short_u16_le..., long_u16_len, long_u16_le..., lang_id_u32)...] */
                    uint8_t cnt = v[0];
                    size_t o = 1;
                    char *trad_l = NULL, *trad_s = NULL;
                    for (uint8_t i = 0; i < cnt && o < l; i++) {
                        size_t sb = (size_t)v[o++] * 2;
                        if (o + sb + 1 > l) break;
                        char *stxt = (sb > 0) ? decode_bytes_text(v + o, sb, 1, 0, false) : g_strdup("");
                        o += sb;
                        size_t lb = (size_t)v[o++] * 2;
                        if (o + lb + 4 > l) { g_free(stxt); break; }
                        char *ltxt = (lb > 0) ? decode_bytes_text(v + o, lb, 1, 0, false) : g_strdup("");
                        o += lb;
                        uint32_t lid = (uint32_t)v[o] | ((uint32_t)v[o + 1] << 8) |
                                       ((uint32_t)v[o + 2] << 16) | ((uint32_t)v[o + 3] << 24);
                        o += 4;
                        if (lid == 2 /* zh-simp */) {
                            set_str(&zh_long, ltxt);
                            set_str(&zh_short, stxt);
                        } else if (lid == 1 /* zh-trad */ && !trad_l) {
                            trad_l = ltxt;
                            trad_s = stxt;
                        } else {
                            g_free(ltxt);
                            g_free(stxt);
                        }
                    }
                    if (*zh_long == '\0' && trad_l) set_str(&zh_long, trad_l);
                    else g_free(trad_l);
                    if (*zh_short == '\0' && trad_s) set_str(&zh_short, trad_s);
                    else g_free(trad_s);
                } else if (t == 0x14 && l >= 4) {
                    uint32_t ns = (uint32_t)v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
                    static const char *const src_names[] = { "unknown", "ons", "pnn", "nitz", "se13", "mcc_mnc", "spn" };
                    if (ns < 7) src_str = src_names[ns];
                } else if (t == 0x15 && l >= 2) {
                    show_spn = (v[0] == 1);
                    show_plmn = (v[1] == 1);
                }
                pos += 3 + l;
            }
        }
    }

    close(sock);

    /* Determine effective source and populate unified output */
    if (*nitz_long != '\0' || *nitz_short != '\0')
        src_str = "nitz";
    else if (*pnn_long != '\0' || *pnn_short != '\0')
        src_str = "pnn";
    else if (*ons != '\0')
        src_str = "ons";

    const char *best_long  = (*nitz_long != '\0')  ? nitz_long  :
                             ((*pnn_long != '\0')  ? pnn_long   :
                             ((*ons != '\0')       ? ons        :
                             ((*zh_long != '\0')   ? zh_long    : eons_long)));
    const char *best_short = (*nitz_short != '\0') ? nitz_short :
                             ((*pnn_short != '\0') ? pnn_short  :
                             ((*zh_short != '\0')  ? zh_short   : eons_short));

    printf("{\"ok\":true,\"spn\":");
    json_print_escaped(spn);
    printf(",\"spn_b1\":%d,\"spn_b2\":%d",
           has_spn_cond ? (spn_cond & 1) : -1,
           has_spn_cond ? ((spn_cond >> 1) & 1) : -1);
    printf(",\"nitz_long\":");
    json_print_escaped(nitz_long);
    printf(",\"nitz_short\":");
    json_print_escaped(nitz_short);
    printf(",\"pnn_long\":");
    json_print_escaped(pnn_long);
    printf(",\"zh_long\":");
    json_print_escaped(zh_long);
    printf(",\"eons_long\":");
    json_print_escaped(eons_long);
    printf(",\"short_name\":");
    json_print_escaped(best_short);
    printf(",\"long_name\":");
    json_print_escaped(best_long);
    printf(",\"source\":");
    json_print_escaped(src_str);
    printf(",\"show_spn\":%s,\"show_plmn\":%s}\n",
           show_spn ? "true" : "false",
           show_plmn ? "true" : "false");

    g_free(spn);
    g_free(nitz_long);
    g_free(nitz_short);
    g_free(pnn_long);
    g_free(pnn_short);
    g_free(ons);
    g_free(eons_long);
    g_free(eons_short);
    g_free(zh_long);
    g_free(zh_short);
    return 0;
}

static void on_get_mode_ready(GObject *src, GAsyncResult *res, gpointer user_data);

static gboolean read_mode_again(gpointer user_data) {
    NasCtx *ctx = user_data;
    qmi_client_nas_get_system_selection_preference(ctx->nas, NULL, 3, NULL, on_get_mode_ready, ctx);
    return G_SOURCE_REMOVE;
}

static void on_get_mode_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    QmiMessageNasGetSystemSelectionPreferenceOutput *out =
        qmi_client_nas_get_system_selection_preference_finish(QMI_CLIENT_NAS(src), res, NULL);
    QmiNasRatModePreference mask;
    QmiNasNetworkSelectionPreference selection;
    bool ok = out && qmi_message_nas_get_system_selection_preference_output_get_result(out, NULL) &&
        qmi_message_nas_get_system_selection_preference_output_get_mode_preference(out, &mask, NULL) &&
        qmi_message_nas_get_system_selection_preference_output_get_network_selection_preference(out, &selection, NULL);
    if (ok) {
        bool matched = !ctx->expected_mode_mask || ctx->expected_mode_mask == (unsigned)mask;
        if (!matched && g_get_monotonic_time() < ctx->mode_read_deadline) {
            qmi_message_nas_get_system_selection_preference_output_unref(out);
            g_timeout_add(350, read_mode_again, ctx);
            return;
        }
        printf("{\"ok\":%s,\"mode_mask\":%u,\"selection\":\"%s\"%s}\n",
               matched ? "true" : "false", (unsigned)mask,
               selection == QMI_NAS_NETWORK_SELECTION_PREFERENCE_MANUAL ? "manual" :
               selection == QMI_NAS_NETWORK_SELECTION_PREFERENCE_AUTOMATIC ? "auto" : "unknown",
               matched ? "" : ",\"error\":\"rat_readback_mismatch\"");
        ok = matched;
    } else {
        puts("{\"ok\":false,\"error\":\"nas_readback_failed\"}");
    }
    if (out) qmi_message_nas_get_system_selection_preference_output_unref(out);
    finish(ctx, ok ? 0 : 1);
}

static void on_set_pref_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    GError *err = NULL;
    QmiMessageNasSetSystemSelectionPreferenceOutput *out =
        qmi_client_nas_set_system_selection_preference_finish(QMI_CLIENT_NAS(src), res, &err);
    if (!out || !qmi_message_nas_set_system_selection_preference_output_get_result(out, &err)) {
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "set_system_selection_preference failed");
        printf("}\n");
        g_clear_error(&err);
        if (out) qmi_message_nas_set_system_selection_preference_output_unref(out);
        finish(ctx, 1);
        return;
    }
    qmi_message_nas_set_system_selection_preference_output_unref(out);
    if (ctx->expected_mode_mask) {
        ctx->mode_read_deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        read_mode_again(ctx);
        return;
    }
    printf("{\"ok\":true}\n");
    finish(ctx, 0);
}

static void set_5g_first_acq_order(QmiMessageNasSetSystemSelectionPreferenceInput *in) {
    GArray *acq = g_array_new(FALSE, FALSE, sizeof(QmiNasRadioInterface));
    QmiNasRadioInterface r_nr   = QMI_NAS_RADIO_INTERFACE_5GNR;
    QmiNasRadioInterface r_lte  = QMI_NAS_RADIO_INTERFACE_LTE;
    QmiNasRadioInterface r_umts = QMI_NAS_RADIO_INTERFACE_UMTS;
    g_array_append_val(acq, r_nr);
    g_array_append_val(acq, r_lte);
    g_array_append_val(acq, r_umts);
    qmi_message_nas_set_system_selection_preference_input_set_acquisition_order_preference(in, acq, NULL);
    g_array_unref(acq);
}

static const char *fallback_cn_plmn_name(uint16_t mcc, uint16_t mnc) {
    if (mcc == 460) {
        if (mnc == 0 || mnc == 2 || mnc == 4 || mnc == 7 || mnc == 8 || mnc == 13 || mnc == 20)
            return "中国移动";
        if (mnc == 1 || mnc == 6 || mnc == 9 || mnc == 10)
            return "中国联通";
        if (mnc == 3 || mnc == 5 || mnc == 11 || mnc == 12)
            return "中国电信";
        if (mnc == 15)
            return "中国广电";
    }
    return NULL;
}

static char *resolve_plmn_display_name(int qsock, uint32_t qnode, uint32_t qport, uint16_t *txn_io,
                                       uint16_t mcc, uint16_t mnc, bool pcs, const char *desc) {
    char *zh_long = g_strdup("");
    char *eons_long = g_strdup("");

    if (qsock >= 0 && qport != 0) {
        uint8_t rbuf[2048];
        uint8_t tlv44[] = {
            0x01, 0x04, 0x00, (uint8_t)(mcc & 0xFF), (uint8_t)(mcc >> 8), (uint8_t)(mnc & 0xFF), (uint8_t)(mnc >> 8),
            0x10, 0x01, 0x00, 0x01,
            0x11, 0x01, 0x00, (uint8_t)(pcs ? 1 : 0),
            0x12, 0x01, 0x00, 0x01,
            0x13, 0x01, 0x00, 0x01
        };
        ssize_t n44 = qrtr_qmi_sync(qsock, qnode, qport, (*txn_io)++, 0x0044, tlv44, sizeof(tlv44), rbuf, sizeof(rbuf));
        if (n44 >= 7) {
            uint16_t rlen = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
            size_t end = 7 + (size_t)rlen;
            if (end > (size_t)n44) end = (size_t)n44;
            size_t pos = 7;
            while (pos + 3 <= end) {
                uint8_t t = rbuf[pos];
                uint16_t l = (uint16_t)rbuf[pos + 1] | ((uint16_t)rbuf[pos + 2] << 8);
                const uint8_t *v = rbuf + pos + 3;
                if (pos + 3 + l > end) break;
                if (t == 0x10 && l >= 6) {
                    size_t o = 0;
                    uint8_t sl = v[1];
                    o += 2;
                    if (o + sl <= l) o += sl;
                    if (o + 4 <= l) {
                        uint8_t shl = v[o + 3];
                        o += 4;
                        if (o + shl <= l) o += shl;
                    }
                    if (o + 4 <= l) {
                        uint8_t lge = v[o], lgsp = v[o + 2], lgl = v[o + 3];
                        o += 4;
                        if (o + lgl <= l && lgl > 0)
                            set_str(&eons_long, decode_bytes_text(v + o, lgl, lge, lgsp, false));
                    }
                } else if (t == 0x13 && l >= 7) {
                    uint8_t cnt = v[0];
                    size_t o = 1;
                    for (uint8_t i = 0; i < cnt && o < l; i++) {
                        size_t sb = (size_t)v[o++] * 2;
                        if (o + sb + 1 > l) break;
                        o += sb;
                        size_t lb = (size_t)v[o++] * 2;
                        if (o + lb + 4 > l) break;
                        char *ltxt = (lb > 0) ? decode_bytes_text(v + o, lb, 1, 0, false) : g_strdup("");
                        o += lb;
                        uint32_t lid = (uint32_t)v[o] | ((uint32_t)v[o + 1] << 8) |
                                       ((uint32_t)v[o + 2] << 16) | ((uint32_t)v[o + 3] << 24);
                        o += 4;
                        if (lid == 2 /* zh-simp */ || (lid == 1 && *zh_long == '\0')) {
                            set_str(&zh_long, ltxt);
                        } else {
                            g_free(ltxt);
                        }
                    }
                }
                pos += 3 + l;
            }
        }
    }

    const char *cn_fb = fallback_cn_plmn_name(mcc, mnc);
    char *best = NULL;
    if (cn_fb) {
        best = g_strdup(cn_fb);
    } else if (*zh_long != '\0') {
        best = g_strdup(zh_long);
    } else if (*eons_long != '\0') {
        best = g_strdup(eons_long);
    } else if (desc && *desc) {
        best = g_strdup(desc);
    } else {
        best = g_strdup_printf(pcs ? "%03u-%03u" : "%03u-%02u", mcc, mnc);
    }
    g_free(zh_long);
    g_free(eons_long);
    return best;
}

typedef struct {
    uint16_t mcc;
    uint16_t mnc;
    bool     pcs;
    bool     current;
    bool     home;
    bool     roaming;
    bool     forbidden;
    bool     preferred;
    bool     has_5g;
    bool     has_4g;
    char     desc[64];
} ScannedPlmn;

static int cmp_scanned_plmn(const void *a, const void *b) {
    const ScannedPlmn *pa = (const ScannedPlmn *)a;
    const ScannedPlmn *pb = (const ScannedPlmn *)b;
    if (pa->current != pb->current) return pa->current ? -1 : 1;
    if (pa->forbidden != pb->forbidden) return pa->forbidden ? 1 : -1;
    if (pa->home != pb->home) return pa->home ? -1 : 1;
    if (pa->preferred != pb->preferred) return pa->preferred ? -1 : 1;
    if (pa->mcc != pb->mcc) return (int)pa->mcc - (int)pb->mcc;
    return (int)pa->mnc - (int)pb->mnc;
}

static void on_scan_ready(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    GError *err = NULL;
    QmiMessageNasNetworkScanOutput *out =
        qmi_client_nas_network_scan_finish(QMI_CLIENT_NAS(src), res, &err);

    if (!out || !qmi_message_nas_network_scan_output_get_result(out, &err)) {
        if (!ctx->scan_retried) {
            ctx->scan_retried = true;
            g_clear_error(&err);
            if (out) qmi_message_nas_network_scan_output_unref(out);
            QmiMessageNasNetworkScanInput *in2 = qmi_message_nas_network_scan_input_new();
            qmi_message_nas_network_scan_input_set_network_type(in2, QMI_NAS_NETWORK_SCAN_TYPE_LTE, NULL);
            qmi_client_nas_network_scan(ctx->nas, in2, 55, NULL, on_scan_ready, ctx);
            qmi_message_nas_network_scan_input_unref(in2);
            return;
        }
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "network_scan failed");
        printf("}\n");
        g_clear_error(&err);
        if (out) qmi_message_nas_network_scan_output_unref(out);
        finish(ctx, 1);
        return;
    }

    GArray *net_info = NULL;
    GArray *rat_info = NULL;
    GArray *pcs_info = NULL;
    qmi_message_nas_network_scan_output_get_network_information(out, &net_info, NULL);
    qmi_message_nas_network_scan_output_get_radio_access_technology(out, &rat_info, NULL);
    qmi_message_nas_network_scan_output_get_mnc_pcs_digit_include_status(out, &pcs_info, NULL);

    ScannedPlmn items[32];
    int cnt = 0;

    if (net_info) {
        for (guint i = 0; i < net_info->len && cnt < 32; i++) {
            QmiMessageNasNetworkScanOutputNetworkInformationElement *el =
                &g_array_index(net_info, QmiMessageNasNetworkScanOutputNetworkInformationElement, i);
            if (el->mcc == 0) continue;
            int idx = -1;
            for (int k = 0; k < cnt; k++) {
                if (items[k].mcc == el->mcc && items[k].mnc == el->mnc) { idx = k; break; }
            }
            if (idx < 0) {
                idx = cnt++;
                memset(&items[idx], 0, sizeof(items[idx]));
                items[idx].mcc = el->mcc;
                items[idx].mnc = el->mnc;
                items[idx].pcs = (el->mnc >= 100);
            }
            if (el->network_status & QMI_NAS_NETWORK_STATUS_CURRENT_SERVING) items[idx].current = true;
            if (el->network_status & QMI_NAS_NETWORK_STATUS_HOME)            items[idx].home = true;
            if (el->network_status & QMI_NAS_NETWORK_STATUS_ROAMING)         items[idx].roaming = true;
            if (el->network_status & QMI_NAS_NETWORK_STATUS_FORBIDDEN)       items[idx].forbidden = true;
            if (el->network_status & QMI_NAS_NETWORK_STATUS_PREFERRED)       items[idx].preferred = true;
            if (el->description && el->description[0] && items[idx].desc[0] == '\0')
                snprintf(items[idx].desc, sizeof(items[idx].desc), "%s", el->description);
        }
    }

    if (pcs_info) {
        for (guint i = 0; i < pcs_info->len; i++) {
            QmiMessageNasNetworkScanOutputMncPcsDigitIncludeStatusElement *pe =
                &g_array_index(pcs_info, QmiMessageNasNetworkScanOutputMncPcsDigitIncludeStatusElement, i);
            for (int k = 0; k < cnt; k++) {
                if (items[k].mcc == pe->mcc && items[k].mnc == pe->mnc)
                    items[k].pcs = pe->includes_pcs_digit || (pe->mnc >= 100);
            }
        }
    }

    if (rat_info) {
        for (guint i = 0; i < rat_info->len; i++) {
            QmiMessageNasNetworkScanOutputRadioAccessTechnologyElement *re =
                &g_array_index(rat_info, QmiMessageNasNetworkScanOutputRadioAccessTechnologyElement, i);
            for (int k = 0; k < cnt; k++) {
                if (items[k].mcc == re->mcc && items[k].mnc == re->mnc) {
                    if (re->radio_interface == QMI_NAS_RADIO_INTERFACE_5GNR) items[k].has_5g = true;
                    else if (re->radio_interface == QMI_NAS_RADIO_INTERFACE_LTE) items[k].has_4g = true;
                }
            }
        }
    }

    if (cnt == 0 && !ctx->scan_retried) {
        ctx->scan_retried = true;
        qmi_message_nas_network_scan_output_unref(out);
        QmiMessageNasNetworkScanInput *in2 = qmi_message_nas_network_scan_input_new();
        qmi_message_nas_network_scan_input_set_network_type(
            in2, (QmiNasNetworkScanType)(QMI_NAS_NETWORK_SCAN_TYPE_LTE | (1 << 6)), NULL);
        qmi_client_nas_network_scan(ctx->nas, in2, 58, NULL, on_scan_ready, ctx);
        qmi_message_nas_network_scan_input_unref(in2);
        return;
    }

    if (cnt > 1)
        qsort(items, (size_t)cnt, sizeof(ScannedPlmn), cmp_scanned_plmn);

    int qsock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    uint32_t qnode = 0, qport = 0;
    uint16_t txn = 10;
    if (qsock >= 0 && qrtr_find_nas_port(qsock, &qnode, &qport) < 0) {
        close(qsock);
        qsock = -1;
    }

    bool lte_only_mode = (ctx->argc >= 3 && strcmp(ctx->argv[2], "lte") == 0);
    bool fast_auto_scan = !(ctx->argc >= 3 && strcmp(ctx->argv[2], "nr") == 0) && !lte_only_mode && !ctx->scan_retried;

    printf("{\"ok\":true,\"count\":%d,\"items\":[", cnt);
    for (int i = 0; i < cnt; i++) {
        char mcc_s[8], mnc_s[8], plmn_s[16];
        snprintf(mcc_s, sizeof(mcc_s), "%03u", items[i].mcc);
        snprintf(mnc_s, sizeof(mnc_s), items[i].pcs ? "%03u" : "%02u", items[i].mnc);
        snprintf(plmn_s, sizeof(plmn_s), "%s-%s", mcc_s, mnc_s);
        const char *rat_s = fast_auto_scan ? "5G/4G" :
                            ((items[i].has_5g && items[i].has_4g) ? "5G/4G" :
                            (items[i].has_5g ? "5G" : (items[i].has_4g ? "4G" : "5G/4G")));
        char *disp = resolve_plmn_display_name(qsock, qnode, qport, &txn,
                                               items[i].mcc, items[i].mnc, items[i].pcs, items[i].desc);
        if (i > 0) putchar(',');
        printf("{\"mcc\":\"%s\",\"mnc\":\"%s\",\"plmn\":\"%s\",\"name\":", mcc_s, mnc_s, plmn_s);
        json_print_escaped(disp);
        printf(",\"rat\":\"%s\",\"current\":%s,\"home\":%s,\"forbidden\":%s}",
               rat_s,
               items[i].current ? "true" : "false",
               items[i].home ? "true" : "false",
               items[i].forbidden ? "true" : "false");
        g_free(disp);
    }
    printf("]}\n");

    if (qsock >= 0) close(qsock);
    qmi_message_nas_network_scan_output_unref(out);
    finish(ctx, 0);
}

static bool set_selection(QmiMessageNasSetSystemSelectionPreferenceInput *in,
                          int argc, char **args) {
    if (argc == 1 && (!strcmp(args[0], "auto") || !strcmp(args[0], "automatic"))) {
        return qmi_message_nas_set_system_selection_preference_input_set_network_selection_preference(
            in, QMI_NAS_NETWORK_SELECTION_PREFERENCE_AUTOMATIC, 0, 0, NULL);
    }
    if (argc != 3 || strcmp(args[0], "manual")) return false;

    const char *mcc = args[1], *mnc = args[2];
    size_t mnc_len = strlen(mnc);
    if (strlen(mcc) != 3 || mnc_len < 1 || mnc_len > 3 ||
        strspn(mcc, "0123456789") != 3 || strspn(mnc, "0123456789") != mnc_len) return false;
    return qmi_message_nas_set_system_selection_preference_input_set_network_selection_preference(
               in, QMI_NAS_NETWORK_SELECTION_PREFERENCE_MANUAL, atoi(mcc), atoi(mnc), NULL) &&
           qmi_message_nas_set_system_selection_preference_input_set_mnc_pcs_digit_include_status(
               in, mnc_len == 3, NULL);
}

static void run_nas_command(NasCtx *ctx) {
    const char *cmd = ctx->argv[1];

    if (!strcmp(cmd, "get-mode-mask")) {
        qmi_client_nas_get_system_selection_preference(ctx->nas, NULL, 6, NULL, on_get_mode_ready, ctx);
        return;
    }

    if (strcmp(cmd, "plmn-scan") == 0) {
        QmiMessageNasNetworkScanInput *sin = qmi_message_nas_network_scan_input_new();
        /* Fast ~16s LTE SIB1 PLMN discovery in auto/4G mode (3GPP PLMN lock still camps 5G SA first);
         * use 0x40 (NG-RAN) when modem is locked to 5G SA-only (LTE radio disabled). */
        const char *sub = (ctx->argc >= 3) ? ctx->argv[2] : "auto";
        QmiNasNetworkScanType smask = (strcmp(sub, "nr") == 0)
            ? (QmiNasNetworkScanType)(1 << 6)
            : QMI_NAS_NETWORK_SCAN_TYPE_LTE;
        qmi_message_nas_network_scan_input_set_network_type(sin, smask, NULL);
        qmi_client_nas_network_scan(ctx->nas, sin, 58, NULL, on_scan_ready, ctx);
        qmi_message_nas_network_scan_input_unref(sin);
        return;
    }

    QmiMessageNasSetSystemSelectionPreferenceInput *in =
        qmi_message_nas_set_system_selection_preference_input_new();
    qmi_message_nas_set_system_selection_preference_input_set_change_duration(
        in, QMI_NAS_CHANGE_DURATION_PERMANENT, NULL);

    if (strcmp(cmd, "fix-acq-order") == 0) {
        set_5g_first_acq_order(in);
    } else if (!strcmp(cmd, "set-plmn") && ctx->argc >= 3) {
        if (!set_selection(in, ctx->argc - 2, ctx->argv + 2)) {
            puts("{\"ok\":false,\"error\":\"invalid_plmn\"}");
            qmi_message_nas_set_system_selection_preference_input_unref(in);
            finish(ctx, 1);
            return;
        }
        set_5g_first_acq_order(in);
    } else if ((!strcmp(cmd, "set-mode") || !strcmp(cmd, "set-mode-mask")) && ctx->argc >= 3) {
        const char *m = ctx->argv[2];
        unsigned long pref = 0;
        if (!strcmp(cmd, "set-mode-mask")) {
            if (m[0] && strspn(m, "0123456789") == strlen(m))
                pref = strtoul(m, NULL, 10);
        } else if (!strcmp(m, "5g_sa") || !strcmp(m, "nr_only")) {
            pref = QMI_NAS_RAT_MODE_PREFERENCE_5GNR;
        } else if (!strcmp(m, "5g_4g") || !strcmp(m, "5g_nsa")) {
            pref = QMI_NAS_RAT_MODE_PREFERENCE_LTE | QMI_NAS_RAT_MODE_PREFERENCE_5GNR;
        } else if (!strcmp(m, "4g_only") || !strcmp(m, "lte_only") || !strcmp(m, "lte")) {
            pref = QMI_NAS_RAT_MODE_PREFERENCE_LTE;
        } else if (!strcmp(m, "auto")) {
            pref = QMI_NAS_RAT_MODE_PREFERENCE_UMTS | QMI_NAS_RAT_MODE_PREFERENCE_LTE | QMI_NAS_RAT_MODE_PREFERENCE_5GNR;
        }
        if (!pref || pref > UINT16_MAX ||
            (ctx->argc > 3 && !set_selection(in, ctx->argc - 3, ctx->argv + 3))) {
            puts("{\"ok\":false,\"error\":\"invalid_mode_or_plmn\"}");
            qmi_message_nas_set_system_selection_preference_input_unref(in);
            finish(ctx, 1);
            return;
        }
        ctx->expected_mode_mask = (unsigned)pref;
        qmi_message_nas_set_system_selection_preference_input_set_mode_preference(in, (QmiNasRatModePreference)pref, NULL);
        if (!strcmp(cmd, "set-mode")) set_5g_first_acq_order(in);
    } else if (strcmp(cmd, "set-bands") == 0 && ctx->argc >= 5) {
        guint64 lte[8], sa[8], nsa[8];
        bool do_lte = false, do_sa = false, do_nsa = false;
        if (!parse_band_spec(ctx->argv[2], k_default_lte_bands, lte, &do_lte) ||
            !parse_band_spec(ctx->argv[3], k_default_nr_bands, sa, &do_sa) ||
            !parse_band_spec(ctx->argv[4], k_default_nr_bands, nsa, &do_nsa)) {
            printf("{\"ok\":false,\"error\":\"频段格式错误\"}\n");
            qmi_message_nas_set_system_selection_preference_input_unref(in);
            finish(ctx, 1);
            return;
        }
        if (do_lte) {
            /* Only send TLV 0x24 (Extended LTE Band Preference, 256-bit).
             * Sending legacy TLV 0x15 alongside TLV 0x24 causes SDX75 to reject with
             * QMI_PROTOCOL_ERROR_INVALID_ARG (48). */
            qmi_message_nas_set_system_selection_preference_input_set_extended_lte_band_preference(
                in, lte[0], lte[1], lte[2], lte[3], NULL);
        }
        if (do_sa) {
            qmi_message_nas_set_system_selection_preference_input_set_nr5g_sa_band_preference(
                in, sa[0], sa[1], sa[2], sa[3], sa[4], sa[5], sa[6], sa[7], NULL);
        }
        if (do_nsa) {
            qmi_message_nas_set_system_selection_preference_input_set_nr5g_nsa_band_preference(
                in, nsa[0], nsa[1], nsa[2], nsa[3], nsa[4], nsa[5], nsa[6], nsa[7], NULL);
        }
    } else if (strcmp(cmd, "reset-all") == 0) {
        guint64 lte[8], nr[8];
        bool dummy;
        parse_band_spec("default", k_default_lte_bands, lte, &dummy);
        parse_band_spec("default", k_default_nr_bands, nr, &dummy);
        qmi_message_nas_set_system_selection_preference_input_set_mode_preference(
            in, QMI_NAS_RAT_MODE_PREFERENCE_LTE | QMI_NAS_RAT_MODE_PREFERENCE_5GNR, NULL);
        set_5g_first_acq_order(in);
        qmi_message_nas_set_system_selection_preference_input_set_extended_lte_band_preference(
            in, lte[0], lte[1], lte[2], lte[3], NULL);
        qmi_message_nas_set_system_selection_preference_input_set_nr5g_sa_band_preference(
            in, nr[0], nr[1], nr[2], nr[3], nr[4], nr[5], nr[6], nr[7], NULL);
        qmi_message_nas_set_system_selection_preference_input_set_nr5g_nsa_band_preference(
            in, nr[0], nr[1], nr[2], nr[3], nr[4], nr[5], nr[6], nr[7], NULL);
    } else {
        printf("{\"ok\":false,\"error\":\"unknown command\"}\n");
        qmi_message_nas_set_system_selection_preference_input_unref(in);
        finish(ctx, 1);
        return;
    }

    qmi_client_nas_set_system_selection_preference(ctx->nas, in, 6, NULL, on_set_pref_ready, ctx);
    qmi_message_nas_set_system_selection_preference_input_unref(in);
}

static void on_alloc_nas(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    GError *err = NULL;
    QmiClient *cli = qmi_device_allocate_client_finish(QMI_DEVICE(src), res, &err);
    if (!cli) {
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "allocate NAS failed");
        printf("}\n");
        g_clear_error(&err);
        finish(ctx, 1);
        return;
    }
    ctx->nas = QMI_CLIENT_NAS(cli);
    run_nas_command(ctx);
}

static void on_dev_open(GObject *src, GAsyncResult *res, gpointer user_data) {
    NasCtx *ctx = user_data;
    GError *err = NULL;
    if (!qmi_device_open_finish(QMI_DEVICE(src), res, &err)) {
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "qmi_device_open failed");
        printf("}\n");
        g_clear_error(&err);
        finish(ctx, 1);
        return;
    }
    qmi_device_allocate_client(ctx->dev, QMI_SERVICE_NAS, QMI_CID_NONE, 5, NULL, on_alloc_nas, ctx);
}

static void on_dev_new(GObject *src, GAsyncResult *res, gpointer user_data) {
    (void)src;
    NasCtx *ctx = user_data;
    GError *err = NULL;
    ctx->dev = qmi_device_new_finish(res, &err);
    if (!ctx->dev) {
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "qmi_device_new failed");
        printf("}\n");
        g_clear_error(&err);
        finish(ctx, 1);
        return;
    }
    qmi_device_open(ctx->dev, QMI_DEVICE_OPEN_FLAGS_NONE, 5, NULL, on_dev_open, ctx);
}

static void on_bus_new(GObject *src, GAsyncResult *res, gpointer user_data) {
    (void)src;
    NasCtx *ctx = user_data;
    GError *err = NULL;
    ctx->bus = qrtr_bus_new_finish(res, &err);
    if (!ctx->bus) {
        printf("{\"ok\":false,\"error\":");
        json_print_escaped(err ? err->message : "qrtr_bus_new failed");
        printf("}\n");
        g_clear_error(&err);
        finish(ctx, 1);
        return;
    }
    ctx->node = qrtr_bus_peek_node(ctx->bus, 3);
    if (!ctx->node) {
        printf("{\"ok\":false,\"error\":\"QRTR node 3 not found\"}\n");
        finish(ctx, 1);
        return;
    }
    g_object_ref(ctx->node);
    qmi_device_new_from_node(ctx->node, NULL, on_dev_new, ctx);
}

static void read_at_response(int fd, char *out, size_t capacity, unsigned timeout_ms) {
    size_t pos = 0;
    out[0] = '\0';
    gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
    while (pos + 1 < capacity) {
        gint64 rem_us = deadline - g_get_monotonic_time();
        if (rem_us <= 0) break;
        int wait_ms = (int)(rem_us / 1000);
        if (wait_ms > 150) wait_ms = 150;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = read(fd, out + pos, capacity - 1 - pos);
            if (n > 0) {
                pos += (size_t)n;
                out[pos] = '\0';
                if (strncmp(out, "OK\r\n", 4) == 0 || strncmp(out, "ERROR", 5) == 0 ||
                    strstr(out, "\r\nOK\r\n") || strstr(out, "\nOK\r") ||
                    strstr(out, "\r\nERROR") || strstr(out, "+CME ERROR:") ||
                    strstr(out, "+CMS ERROR:")) {
                    break;
                }
            }
        }
    }
}

/* Classify activation before opening the transport. Verify explicit CIDs
 * against a fresh context listing on the same transport before sending. */
static gboolean parse_cgact(const char *cmd, gboolean cids[256]) {
    char normalized[280];
    size_t n = 0;
    for (; *cmd && n + 1 < sizeof(normalized); cmd++) {
        if (!g_ascii_isspace(*cmd)) normalized[n++] = g_ascii_toupper(*cmd);
    }
    normalized[n] = '\0';
    const char *p = strstr(normalized, "+CGACT=");
    if (!p) return FALSE;
    /* Do not accept compound activation commands in the passthrough. */
    if (strchr(normalized, ';')) return TRUE;
    p += sizeof("+CGACT=") - 1;
    if (!strcmp(p, "?")) return FALSE;
    char *end;
    long state = strtol(p, &end, 10);
    if (end == p || (*end && *end != ',')) return TRUE;
    if (state == 0) return FALSE;
    if (state != 1) return TRUE;
    /* An omitted CID can apply activation to all defined contexts. */
    if (!*end) return TRUE;
    while (*end == ',') {
        p = end + 1;
        long cid = strtol(p, &end, 10);
        if (end == p || cid < 1 || cid > 255) return TRUE;
        cids[cid] = TRUE;
    }
    return *end != '\0';
}

static gboolean check_activation_contexts(const char *response, const gboolean cids[256]) {
    gboolean seen[256] = {FALSE};
    gchar **lines = g_strsplit_set(response, "\r\n", -1);
    const char *last = "";
    gboolean valid = TRUE;
    for (gchar **it = lines; *it; it++) {
        const char *line = g_strstrip(*it);
        if (!*line) continue;
        last = line;
        if (!g_str_has_prefix(line, "+CGDCONT:")) continue;
        unsigned cid;
        char type[32];
        int consumed = 0;
        if (sscanf(line, "+CGDCONT: %3u , \"%31[^\"]\" %n", &cid, type, &consumed) != 2 ||
            !consumed || (line[consumed] && line[consumed] != ',') || cid >= 256) {
            valid = FALSE;
            break;
        }
        if (!cids[cid]) continue;
        if (seen[cid] || (g_ascii_strcasecmp(type, "IP") && g_ascii_strcasecmp(type, "IPV4") &&
                         g_ascii_strcasecmp(type, "IPV6") && g_ascii_strcasecmp(type, "IPV4V6") &&
                         g_ascii_strcasecmp(type, "PPP") && g_ascii_strcasecmp(type, "NON-IP"))) {
            valid = FALSE;
            break;
        }
        seen[cid] = TRUE;
    }
    valid = valid && !strcmp(last, "OK");
    for (unsigned i = 1; valid && i < 256; i++)
        if (cids[i] && !seen[i]) valid = FALSE;
    g_strfreev(lines);
    return valid;
}

static int run_at_command(const char *cmd) {
    if (strpbrk(cmd, "\r\n")) {
        puts("{\"ok\":false,\"error\":\"AT 调试仅允许单行指令\"}");
        return 1;
    }
    const char *devs[] = { "/dev/smd11", "/dev/smd7", NULL };
    const char probe[] = "AT\r\n";
    char req[280];
    int rlen = snprintf(req, sizeof(req), "%s\r\n", cmd);
    if (rlen <= 2 || rlen >= (int)sizeof(req)) {
        printf("{\"ok\":false,\"error\":\"AT 指令长度不合法\"}\n");
        return 1;
    }
    gboolean activation_cids[256] = {FALSE};
    if (parse_cgact(cmd, activation_cids)) {
        puts("{\"ok\":false,\"error\":\"已拦截全量或格式不明确的 AT 激活指令，请明确指定普通数据 CID\"}");
        return 1;
    }

    char out[4096];
    unsigned timeout_ms =
        (g_str_has_prefix(cmd, "AT+COPS=1,2,") || !strcmp(cmd, "AT+COPS=0") || !strcmp(cmd, "AT+COPS=2"))
            ? 180000 : 1800;
    int fd = -1;
    for (int di = 0; devs[di] != NULL; di++) {
        /* Open WITHOUT O_NONBLOCK so Qualcomm glink_pkt completes its 2ms GLINK_LOCAL_OPEN handshake */
        alarm(3);
        int cfd = open(devs[di], O_RDWR | O_NOCTTY);
        if (cfd < 0) {
            alarm(0);
            continue;
        }

        /* Drain any queued unsolicited packets reported by poll() */
        char drain[512];
        struct pollfd dpfd = { .fd = cfd, .events = POLLIN };
        while (poll(&dpfd, 1, 5) > 0 && (dpfd.revents & POLLIN)) {
            if (read(cfd, drain, sizeof(drain)) <= 0) break;
        }

        ssize_t sent = write(cfd, probe, sizeof(probe) - 1);
        alarm(0);
        if (sent == (ssize_t)(sizeof(probe) - 1)) {
            read_at_response(cfd, out, sizeof(out), 600);
            /* Verify channel actively answers before sending real command */
            if (strncmp(out, "OK\r\n", 4) == 0 || strstr(out, "\nOK\r") ||
                strcmp(out, "0\r") == 0 || strstr(out, "\r0\r") || strstr(out, "\n0\r")) {
                fd = cfd;
                break;
            }
        }
        close(cfd);
    }

    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"基带 AT 通道无有效响应\"}\n");
        return 1;
    }

    for (unsigned i = 1; i < G_N_ELEMENTS(activation_cids); i++) {
        if (!activation_cids[i]) continue;
        const char query[] = "AT+CGDCONT?\r\n";
        alarm(3);
        ssize_t sent = write(fd, query, sizeof(query) - 1);
        alarm(0);
        if (sent == sizeof(query) - 1)
            read_at_response(fd, out, sizeof(out), 1800);
        if (sent != sizeof(query) - 1 || !check_activation_contexts(out, activation_cids)) {
            close(fd);
            puts("{\"ok\":false,\"error\":\"已拦截 Ethernet 或类型未确认的 CID；Ethernet 请使用 WDS 拨号\"}");
            return 1;
        }
        break;
    }

    if (g_ascii_strcasecmp(cmd, "AT") != 0) {
        alarm(3);
        ssize_t sent = write(fd, req, (size_t)rlen);
        alarm(0);
        if (sent != rlen) {
            close(fd);
            printf("{\"ok\":false,\"error\":\"写入基带 AT 通道失败\"}\n");
            return 1;
        }
        read_at_response(fd, out, sizeof(out), timeout_ms);
    }
    close(fd);

    /* Normalize CRLF -> LF and trim outer whitespace */
    char clean_out[4096];
    size_t ci = 0;
    for (size_t i = 0; out[i] && ci + 1 < sizeof(clean_out); i++) {
        if (out[i] == '\r') continue;
        clean_out[ci++] = out[i];
    }
    while (ci > 0 && (clean_out[ci - 1] == '\n' || clean_out[ci - 1] == ' ')) ci--;
    clean_out[ci] = '\0';
    const char *start = clean_out;
    while (*start == '\n' || *start == ' ') start++;

    if (!*start || g_ascii_strcasecmp(start, cmd) == 0) {
        printf("{\"ok\":false,\"error\":\"基带未返回 AT 命令结果\"}\n");
        return 1;
    }

    printf("{\"ok\":true,\"cmd\":");
    json_print_escaped(cmd);
    printf(",\"response\":");
    json_print_escaped(start);
    printf("}\n");
    return 0;
}

/* Best-effort hint before radio registration. Never create, truncate or
 * acquire the collector's lock, and never block a modem operation on it. */
static void hint_signaling_prewarm(void) {
    int fd = open("/tmp/u60-signaling.lock", O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1)
        (void)futimens(fd, NULL);
    close(fd);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("{\"ok\":false,\"error\":\"missing subcommand\"}\n");
        return 1;
    }
    if (strcmp(argv[1], "uim-read-ef") == 0)
        return argc == 4 ? read_uim_ef(argv[2], argv[3]) : 1;
    if (strcmp(argv[1], "at") == 0 && argc >= 3) {
        if (!g_ascii_strcasecmp(argv[2], "AT+CFUN=1")) hint_signaling_prewarm();
        return run_at_command(argv[2]);
    }
    if (strcmp(argv[1], "plmn-name") == 0 || strcmp(argv[1], "op-name") == 0) {
        const char *mcc_s = (argc >= 4) ? argv[2] : "";
        const char *mnc_s = (argc >= 4) ? argv[3] : "";
        return run_raw_operator_name(mcc_s, mnc_s);
    }
    if (strncmp(argv[1], "sms-", 4) == 0) {
        return run_wms_command(argc, argv);
    }
    if (!strcmp(argv[1], "reset-all") || (argc >= 3 &&
        (!strcmp(argv[1], "set-mode") || !strcmp(argv[1], "set-mode-mask") ||
         !strcmp(argv[1], "set-plmn") || !strcmp(argv[1], "set-bands"))))
        hint_signaling_prewarm();
    NasCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.argc = argc;
    ctx.argv = argv;
    ctx.exit_code = 1;
    ctx.loop = g_main_loop_new(NULL, FALSE);

    qrtr_bus_new(2000, NULL, on_bus_new, &ctx);
    g_main_loop_run(ctx.loop);

    if (ctx.nas) g_object_unref(ctx.nas);
    if (ctx.dev) g_object_unref(ctx.dev);
    if (ctx.node) g_object_unref(ctx.node);
    if (ctx.bus) g_object_unref(ctx.bus);
    g_main_loop_unref(ctx.loop);
    return ctx.exit_code;
}
