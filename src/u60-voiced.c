// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-voiced.c - Native Snapdragon X75 (SDXPINN) VoNR/VoLTE/CS Voice Call Daemon,
 *                AudioReach QAHW DSP PCM Bridge, Standard SIP/RTP Registrar & UAS/UAC,
 *                and HTTPS/WSS Browser WebAudio Gateway for U60 Pro (OpenWrt 25.12.6)
 *
 * Daemon runtime (loads stock AudioReach libqahw.so):
 *   /proc/1/root/lib/ld-musl-aarch64.so.1 --library-path /proc/1/root/usr/lib:/proc/1/root/lib /usr/libexec/u60-voiced
 *
 * Fast IPC client mode (runs natively in OpenWrt):
 *   /usr/libexec/u60-voiced ctl '{"cmd":"status"}'
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define VOICE_CFG_PATH    "/data/openwrt-custom/state/voice.json"
#define VOICE_PREFER_DATA_V2 "/data/openwrt-custom/state/.voice-prefer-data-v2"
#define VOICE_HIST_PATH   "/data/openwrt-custom/state/voice-history.json"
#define VM_DIR_PATH       "/data/openwrt-custom/state/voicemail"
#define VM_INDEX_PATH     "/data/openwrt-custom/state/voicemail/index.json"
#define VM_GREET_PATH     "/data/openwrt-custom/state/voicemail/greeting.wav"
#define VOICE_STATE_PATH  "/tmp/u60-voice-state.json"
#define VOICE_SOCK_PATH   "/tmp/u60-voiced.sock"
#define TLS_CERT_PATH     "/data/openwrt-custom/state/u60-tls.crt"
#define TLS_KEY_PATH      "/data/openwrt-custom/state/u60-tls.key"
#define VOICE_ENV_SH      "/usr/libexec/u60-voice-env.sh"

#define PCM_RATE              16000
#define PCM_FRAME_SAMPLES     320   /* 20 ms @ 16000 Hz */
#define PCM_FRAME_BYTES       640   /* 320 * sizeof(int16_t) */
#define UL_RING_CAP           6400  /* 400 ms @ 16000 Hz */
#define UL_MAX_QUEUE_SAMPLES  2240  /* 140 ms @ 16000 Hz */
#define RTP_PAYLOAD_20MS      160   /* 20 ms RTP payload bytes & 8kHz RTP clock ticks (G.722 & G.711) */
#define MAX_HIST_ITEMS    50
#define MAX_VM_ITEMS      30
#define MAX_WS_CLIENTS    8

/* -------------------- QMI Voice Constants (Service 9) -------------------- */
#define QMI_SVC_VOICE                   9
#define QMI_SVC_IMSS                    18
#define QMI_SVC_IMSA                    33

#define QMI_VOICE_IND_REGISTER          0x0003
#define QMI_VOICE_DIAL_CALL             0x0020
#define QMI_VOICE_END_CALL              0x0021
#define QMI_VOICE_ANSWER_CALL           0x0022
#define QMI_VOICE_BURST_DTMF            0x0028
#define QMI_VOICE_START_CONT_DTMF       0x0029
#define QMI_VOICE_STOP_CONT_DTMF        0x002A
#define QMI_VOICE_ALL_CALL_STATUS_IND   0x002E
#define QMI_VOICE_GET_ALL_CALL_INFO     0x002F
#define QMI_VOICE_MANAGE_CALLS          0x0031
#define QMI_VOICE_BIND_SUBSCRIPTION     0x0048
#define QMI_VOICE_SETUP_ANSWER          0x005C

#define QMI_CALL_STATE_ORIGINATION      0x01
#define QMI_CALL_STATE_INCOMING         0x02
#define QMI_CALL_STATE_CONVERSATION     0x03
#define QMI_CALL_STATE_CC_IN_PROGRESS   0x04
#define QMI_CALL_STATE_ALERTING         0x05
#define QMI_CALL_STATE_HOLD             0x06
#define QMI_CALL_STATE_WAITING          0x07
#define QMI_CALL_STATE_DISCONNECTING    0x08
#define QMI_CALL_STATE_END              0x09
#define QMI_CALL_STATE_SETUP            0x0A

/* -------------------- QAHW ABI Definitions (Verified 88B attr) -------------------- */
typedef void qahw_module_handle_t;
typedef void qahw_stream_handle_t;

enum {
    QAHW_STREAM_INPUT        = 0,
    QAHW_STREAM_OUTPUT       = 1,
    QAHW_STREAM_INPUT_OUTPUT = 2,
};

enum {
    QAHW_AUDIO_PLAYBACK_VOICE_CALL_MUSIC = 5,
    QAHW_AUDIO_CAPTURE_VOICE_CALL_RX     = 12,
    QAHW_VOICE_CALL                      = 15,
};

#define AUDIO_FORMAT_PCM_16_BIT      0x1u
#define AUDIO_CHANNEL_OUT_MONO       0x1u
#define AUDIO_CHANNEL_OUT_STEREO     0x3u
#define AUDIO_CHANNEL_IN_MONO        0x10u
#define AUDIO_DEVICE_OUT_SPEAKER     0x2u
#define AUDIO_DEVICE_IN_BACK_MIC     0x80000080u

/* Exact 88-byte struct verified against zte_route_hal_voice_test disassembly:
 * +0x00: type (4B), +0x04: direction (4B), +0x08: sample_rate (4B),
 * +0x0c: channel_mask (4B), +0x10: format (4B), +0x14..+0x4f: offload_info & frame_count (60B),
 * +0x50: const char *vsid (8B) -> total = 0x58 (88) bytes. */
struct qahw_stream_attributes_abi {
    uint32_t type;
    uint32_t direction;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    uint8_t  cfg_pad[60];
    const char *vsid;
};
_Static_assert(sizeof(struct qahw_stream_attributes_abi) == 88, "qahw_stream_attributes_abi must be 88 bytes");

typedef struct {
    void    *buffer;
    size_t   size;
    size_t   offset;
    int64_t *timestamp;
    uint32_t flags;
    uint32_t pad;
} qahw_buffer_abi_t;

struct qahw_channel_vol_abi {
    uint32_t channel;
    float    vol;
};

struct qahw_volume_data_abi {
    uint32_t num_of_channels;
    uint32_t pad;
    struct qahw_channel_vol_abi *vol_pair;
};

struct qahw_mute_data_abi {
    bool     enable;
    uint8_t  pad[3];
    uint32_t direction;
};

typedef qahw_module_handle_t *(*qahw_load_module_fn)(const char *hw_module_id);
typedef int (*qahw_unload_module_fn)(qahw_module_handle_t *hw_module);
typedef int (*qahw_stream_open_fn)(qahw_module_handle_t *hw_module,
                                   struct qahw_stream_attributes_abi attr,
                                   uint32_t num_of_devices,
                                   uint32_t *devices,
                                   uint32_t no_of_modifiers,
                                   void *modifiers,
                                   void *cb,
                                   void *cookie,
                                   qahw_stream_handle_t **stream_handle);
typedef int (*qahw_stream_close_fn)(qahw_stream_handle_t *stream_handle);
typedef int (*qahw_stream_start_fn)(qahw_stream_handle_t *stream_handle);
typedef int (*qahw_stream_stop_fn)(qahw_stream_handle_t *stream_handle);
typedef int32_t (*qahw_stream_standby_fn)(qahw_stream_handle_t *stream_handle);
typedef int (*qahw_stream_set_volume_fn)(qahw_stream_handle_t *stream_handle,
                                         struct qahw_volume_data_abi vol_data);
typedef int (*qahw_stream_set_mute_fn)(qahw_stream_handle_t *stream_handle,
                                       struct qahw_mute_data_abi mute_data);
typedef ssize_t (*qahw_stream_read_fn)(qahw_stream_handle_t *stream_handle,
                                       qahw_buffer_abi_t *in_buf);
typedef ssize_t (*qahw_stream_write_fn)(qahw_stream_handle_t *stream_handle,
                                        qahw_buffer_abi_t *out_buf);
typedef int32_t (*qahw_stream_get_buffer_size_fn)(const qahw_stream_handle_t *stream_handle,
                                                  size_t *in_buffer, size_t *out_buffer);

/* -------------------- OpenSSL Dynamic Function Pointers -------------------- */
typedef void SSL_METHOD;
typedef void SSL_CTX;
typedef void SSL;

typedef const SSL_METHOD *(*TLS_server_method_fn)(void);
typedef SSL_CTX *(*SSL_CTX_new_fn)(const SSL_METHOD *meth);
typedef void (*SSL_CTX_free_fn)(SSL_CTX *ctx);
typedef int (*SSL_CTX_use_certificate_file_fn)(SSL_CTX *ctx, const char *file, int type);
typedef int (*SSL_CTX_use_PrivateKey_file_fn)(SSL_CTX *ctx, const char *file, int type);
typedef SSL *(*SSL_new_fn)(SSL_CTX *ctx);
typedef void (*SSL_free_fn)(SSL *ssl);
typedef int (*SSL_set_fd_fn)(SSL *ssl, int fd);
typedef int (*SSL_accept_fn)(SSL *ssl);
typedef int (*SSL_read_fn)(SSL *ssl, void *buf, int num);
typedef int (*SSL_write_fn)(SSL *ssl, const void *buf, int num);
typedef int (*SSL_pending_fn)(const SSL *ssl);
typedef int (*SSL_shutdown_fn)(SSL *ssl);

static struct {
    void *dl_ssl;
    void *dl_crypto;
    SSL_CTX *ctx;
    TLS_server_method_fn            fn_method;
    SSL_CTX_new_fn                  fn_ctx_new;
    SSL_CTX_free_fn                 fn_ctx_free;
    SSL_CTX_use_certificate_file_fn fn_use_cert;
    SSL_CTX_use_PrivateKey_file_fn  fn_use_key;
    SSL_new_fn                      fn_new;
    SSL_free_fn                     fn_free;
    SSL_set_fd_fn                   fn_set_fd;
    SSL_accept_fn                   fn_accept;
    SSL_read_fn                     fn_read;
    SSL_write_fn                    fn_write;
    SSL_pending_fn                  fn_pending;
    SSL_shutdown_fn                 fn_shutdown;
    bool ready;
} g_tls;

/* -------------------- Built-in MD5 (SIP Digest) & SHA-1/Base64 (RFC 6455 WS) -------------------- */
typedef struct {
    uint32_t s[4];
    uint64_t count;
    uint8_t  buf[64];
} md5_ctx_t;

static uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void md5_block(md5_ctx_t *c, const uint8_t b[64]) {
    static const uint32_t k[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };
    static const uint8_t r[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = (uint32_t)b[i*4] | ((uint32_t)b[i*4+1]<<8) | ((uint32_t)b[i*4+2]<<16) | ((uint32_t)b[i*4+3]<<24);
    uint32_t a = c->s[0], d0 = c->s[1], c0 = c->s[2], d = c->s[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16)      { f = (d0 & c0) | ((~d0) & d); g = i; }
        else if (i < 32) { f = (d & d0) | ((~d) & c0);  g = (5*i + 1) & 15; }
        else if (i < 48) { f = d0 ^ c0 ^ d;             g = (3*i + 5) & 15; }
        else             { f = c0 ^ (d0 | (~d));        g = (7*i) & 15; }
        uint32_t tmp = d;
        d = c0; c0 = d0;
        d0 = d0 + rotl32(a + f + k[i] + m[g], r[i]);
        a = tmp;
    }
    c->s[0] += a; c->s[1] += d0; c->s[2] += c0; c->s[3] += d;
}

static void md5_hex(const char *in, char out_hex[33]) {
    md5_ctx_t c = { .s = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 }, .count = 0 };
    size_t len = strlen(in);
    size_t i = 0;
    while (i + 64 <= len) { md5_block(&c, (const uint8_t *)in + i); i += 64; }
    size_t rem = len - i;
    memset(c.buf, 0, 64);
    if (rem) memcpy(c.buf, in + i, rem);
    c.buf[rem] = 0x80;
    if (rem >= 56) {
        md5_block(&c, c.buf);
        memset(c.buf, 0, 64);
    }
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int j = 0; j < 8; j++) c.buf[56 + j] = (uint8_t)(bits >> (j * 8));
    md5_block(&c, c.buf);
    uint8_t dig[16];
    for (int j = 0; j < 4; j++) {
        dig[j*4+0] = (uint8_t)(c.s[j] & 0xff);
        dig[j*4+1] = (uint8_t)((c.s[j] >> 8) & 0xff);
        dig[j*4+2] = (uint8_t)((c.s[j] >> 16) & 0xff);
        dig[j*4+3] = (uint8_t)((c.s[j] >> 24) & 0xff);
    }
    for (int j = 0; j < 16; j++) snprintf(out_hex + j * 2, 3, "%02x", dig[j]);
    out_hex[32] = '\0';
}

static void sha1_ws_accept(const char *ws_key, char out_b64[32]) {
    if (!ws_key || strlen(ws_key) > 64) {
        out_b64[0] = '\0';
        return;
    }
    char msg[160];
    int mlen = snprintf(msg, sizeof(msg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", ws_key);
    if (mlen <= 0 || (size_t)mlen >= sizeof(msg)) {
        out_b64[0] = '\0';
        return;
    }
    uint8_t pad[256];
    memset(pad, 0, sizeof(pad));
    memcpy(pad, msg, (size_t)mlen);
    pad[mlen] = 0x80;
    size_t tot = (((size_t)mlen + 9 + 63) / 64) * 64;
    uint64_t bits = (uint64_t)mlen * 8ULL;
    for (int i = 0; i < 8; i++) pad[tot - 1 - i] = (uint8_t)(bits >> (i * 8));

    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
    for (size_t off = 0; off < tot; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)pad[off+i*4]<<24) | ((uint32_t)pad[off+i*4+1]<<16) |
                   ((uint32_t)pad[off+i*4+2]<<8) | (uint32_t)pad[off+i*4+3];
        for (int i = 16; i < 80; i++)
            w[i] = rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6; }
            uint32_t t = rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl32(b, 30); b = a; a = t;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    uint8_t dig[20];
    uint32_t hs[5] = { h0, h1, h2, h3, h4 };
    for (int i = 0; i < 5; i++) {
        dig[i*4+0] = (uint8_t)(hs[i] >> 24);
        dig[i*4+1] = (uint8_t)(hs[i] >> 16);
        dig[i*4+2] = (uint8_t)(hs[i] >> 8);
        dig[i*4+3] = (uint8_t)(hs[i]);
    }
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int i = 0; i < 20; i += 3) {
        uint32_t v = ((uint32_t)dig[i] << 16) |
                     ((i + 1 < 20 ? (uint32_t)dig[i+1] : 0) << 8) |
                     (i + 2 < 20 ? (uint32_t)dig[i+2] : 0);
        out_b64[o++] = b64[(v >> 18) & 63];
        out_b64[o++] = b64[(v >> 12) & 63];
        out_b64[o++] = (i + 1 < 20) ? b64[(v >> 6) & 63] : '=';
        out_b64[o++] = (i + 2 < 20) ? b64[v & 63] : '=';
    }
    out_b64[o] = '\0';
}

/* -------------------- ITU-T G.711 (PCMU/PCMA) & G.722 (16kHz Wideband) Codecs -------------------- */
static uint8_t pcm16_to_ulaw(int16_t pcm) {
    int mask = 0xFF;
    int s = pcm;
    if (s < 0) { s = -s; mask = 0x7F; }
    if (s > 32635) s = 32635;
    s += 0x84;
    int seg = 0;
    for (int t = 0x100; seg < 7 && s >= t; seg++, t <<= 1) {}
    uint8_t uval = (uint8_t)((seg << 4) | ((s >> (seg + 3)) & 0x0F));
    return (uint8_t)(uval ^ mask);
}

static int16_t ulaw_to_pcm16(uint8_t u) {
    u = ~u;
    int t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4);
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static uint8_t pcm16_to_alaw(int16_t pcm) {
    int mask = 0xD5;
    int s = pcm;
    if (s < 0) { s = -s - 1; mask = 0x55; }
    if (s > 32767) s = 32767;
    int seg = 0;
    for (int t = 0x100; seg < 7 && s >= t; seg++, t <<= 1) {}
    uint8_t aval;
    if (seg == 0) aval = (uint8_t)((s >> 4) & 0x0F);
    else          aval = (uint8_t)((seg << 4) | ((s >> (seg + 3)) & 0x0F));
    return (uint8_t)(aval ^ mask);
}

static int16_t alaw_to_pcm16(uint8_t a) {
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    int seg = (a & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else { t += 0x108; t <<= (seg - 1); }
    return (int16_t)((a & 0x80) ? t : -t);
}

typedef struct {
    int16_t s_predictor;
    int32_t s_zero;
    int8_t  part_reconst_mem[2];
    int16_t prev_qtzd_reconst;
    int16_t pole_mem[2];
    int32_t diff_mem[6];
    int16_t zero_mem[6];
    int16_t log_factor;
    int16_t scale_factor;
} G722Band;

typedef struct {
    int16_t  qmf_mem[24];
    G722Band band[2];
} G722State;

static inline int g722_clip(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline int16_t g722_clip_i16(int v) {
    return (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
}

static void g722_state_init(G722State *st) {
    memset(st, 0, sizeof(*st));
    st->band[0].scale_factor = 8;
    st->band[1].scale_factor = 2;
}

static const int16_t g722_inv_log2[32] = {
    2048, 2093, 2139, 2186, 2233, 2282, 2332, 2383,
    2435, 2489, 2543, 2599, 2656, 2714, 2774, 2834,
    2896, 2960, 3025, 3091, 3158, 3228, 3298, 3371,
    3444, 3520, 3597, 3676, 3756, 3838, 3922, 4008
};
static const int16_t g722_high_step[2] = { 798, -214 };
static const int16_t g722_high_inv_q[4] = { -926, -202, 926, 202 };
static const int16_t g722_low_step[16] = {
     -60, 3042, 1198, 538, 334, 172,  58, -30,
    3042, 1198,  538, 334, 172,  58, -30, -60
};
static const int16_t g722_low_inv_q4[16] = {
       0, -2557, -1612, -1121,  -786,  -530,  -323,  -150,
    2557,  1612,  1121,   786,   530,   323,   150,     0
};
static const int16_t g722_low_inv_q6[64] = {
     -17,   -17,   -17,   -17, -3101, -2738, -2376, -2088,
   -1873, -1689, -1535, -1399, -1279, -1170, -1072,  -982,
    -899,  -822,  -750,  -682,  -618,  -558,  -501,  -447,
    -396,  -347,  -300,  -254,  -211,  -170,  -130,   -91,
    3101,  2738,  2376,  2088,  1873,  1689,  1535,  1399,
    1279,  1170,  1072,   982,   899,   822,   750,   682,
     618,   558,   501,   447,   396,   347,   300,   254,
     211,   170,   130,    91,    54,    17,   -54,   -17
};
static const int16_t g722_low_q[29] = {
      35,   72,  110,  150,  190,  233,  276,  323,
     370,  422,  473,  530,  587,  650,  714,  786,
     858,  940, 1023, 1121, 1219, 1339, 1458, 1612,
    1765, 1980, 2195, 2557, 2919
};

static inline void g722_apply_qmf(const int16_t s[24], int xout[2]) {
    static const int16_t c[12] = { 3, -11, 12, 32, -210, 951, 3876, -805, 362, -156, 53, -11 };
    int e = 0, o = 0;
    for (int i = 0; i < 12; i++) {
        o += (int)s[2 * i]     * (int)c[i];
        e += (int)s[2 * i + 1] * (int)c[11 - i];
    }
    xout[0] = e;
    xout[1] = o;
}

static void g722_adapt_predict(G722Band *b, int cur_diff) {
    int cur_part = (b->s_zero + cur_diff) < 0;
    int sg0 = (cur_part != b->part_reconst_mem[0]) ? 1 : -1;
    int sg1 = (cur_part == b->part_reconst_mem[1]) ? 1 : -1;
    b->part_reconst_mem[1] = b->part_reconst_mem[0];
    b->part_reconst_mem[0] = (int8_t)cur_part;

    b->pole_mem[1] = (int16_t)g722_clip(
        ((sg0 * g722_clip(b->pole_mem[0], -8191, 8191)) >> 5) +
        (sg1 * 128) + ((b->pole_mem[1] * 127) >> 7),
        -12288, 12288);
    int limit = 15360 - b->pole_mem[1];
    b->pole_mem[0] = (int16_t)g722_clip(-192 * sg0 + ((b->pole_mem[0] * 255) >> 8), -limit, limit);

    int sz = 0;
    int d_nz = (cur_diff != 0) ? 1 : 0;
    for (int k = 5; k >= 0; k--) {
        int tmp = (k == 0) ? (cur_diff * 2) : b->diff_mem[k - 1];
        int delta = d_nz * (((b->diff_mem[k] ^ cur_diff) < 0) ? -128 : 128);
        b->zero_mem[k] = (int16_t)(((b->zero_mem[k] * 255) >> 8) + delta);
        b->diff_mem[k] = tmp;
        sz += (tmp * b->zero_mem[k]) >> 15;
    }
    b->s_zero = sz;

    int16_t cur_qr = g722_clip_i16((b->s_predictor + cur_diff) * 2);
    b->s_predictor = g722_clip_i16(b->s_zero +
                                   ((b->pole_mem[0] * cur_qr) >> 15) +
                                   ((b->pole_mem[1] * b->prev_qtzd_reconst) >> 15));
    b->prev_qtzd_reconst = cur_qr;
}

static inline int g722_lin_scale(int log_f) {
    int wd1 = g722_inv_log2[(log_f >> 6) & 31];
    int sh = log_f >> 11;
    return sh < 0 ? (wd1 >> -sh) : (wd1 << sh);
}

static inline void g722_update_low(G722Band *b, int il4) {
    g722_adapt_predict(b, (b->scale_factor * g722_low_inv_q4[il4 & 15]) >> 10);
    b->log_factor   = (int16_t)g722_clip(((b->log_factor * 127) >> 7) + g722_low_step[il4 & 15], 0, 18432);
    b->scale_factor = (int16_t)g722_lin_scale(b->log_factor - (8 << 11));
}

static inline void g722_update_high(G722Band *b, int dhigh, int ih) {
    g722_adapt_predict(b, dhigh);
    b->log_factor   = (int16_t)g722_clip(((b->log_factor * 127) >> 7) + g722_high_step[ih & 1], 0, 22528);
    b->scale_factor = (int16_t)g722_lin_scale(b->log_factor - (10 << 11));
}

/* Encode 2N 16kHz PCM samples -> N RFC 3551 G.722 octets */
static void g722_encode_64k(G722State *st, uint8_t *dst, const int16_t *pcm16k, size_t n_samples) {
    size_t pairs = n_samples >> 1;
    for (size_t i = 0; i < pairs; i++) {
        memmove(st->qmf_mem, st->qmf_mem + 2, 22 * sizeof(int16_t));
        st->qmf_mem[22] = pcm16k[2 * i];
        st->qmf_mem[23] = pcm16k[2 * i + 1];
        int xout[2];
        g722_apply_qmf(st->qmf_mem, xout);
        int xlow  = (xout[0] + xout[1]) >> 14;
        int xhigh = (xout[0] - xout[1]) >> 14;

        int dh_diff = g722_clip_i16(xhigh - st->band[1].s_predictor);
        int dh_abs  = dh_diff ^ (dh_diff >> 31);
        int dh_pred = (141 * st->band[1].scale_factor) >> 8;
        int ihigh   = (dh_abs < dh_pred ? 1 : 0) + (dh_diff >= 0 ? 2 : 0);

        int dl_diff = g722_clip_i16(xlow - st->band[0].s_predictor);
        int dl_lim  = ((dl_diff ^ (dl_diff >> 31)) + 1) << 10;
        int q       = (dl_lim > g722_low_q[8] * st->band[0].scale_factor) ? 9 : 0;
        while (q < 29 && dl_lim > g722_low_q[q] * st->band[0].scale_factor) q++;
        int ilow    = ((dl_diff < 0) ? (q < 2 ? 63 : 33) : 61) - q;

        int dhigh = (st->band[1].scale_factor * g722_high_inv_q[ihigh]) >> 10;
        g722_update_high(&st->band[1], dhigh, ihigh);
        g722_update_low(&st->band[0], ilow >> 2);
        dst[i] = (uint8_t)((ihigh << 6) | (ilow & 0x3F));
    }
}

/* Decode N RFC 3551 G.722 octets -> 2N 16kHz PCM samples */
static void g722_decode_64k(G722State *st, int16_t *out16k, const uint8_t *src, size_t n_bytes) {
    for (size_t i = 0; i < n_bytes; i++) {
        int ihigh = (src[i] >> 6) & 0x03;
        int ilow  = src[i] & 0x3F;

        int rlow  = g722_clip(((st->band[0].scale_factor * g722_low_inv_q6[ilow]) >> 10) +
                              st->band[0].s_predictor, -16384, 16383);
        g722_update_low(&st->band[0], ilow >> 2);

        int dhigh = (st->band[1].scale_factor * g722_high_inv_q[ihigh]) >> 10;
        int rhigh = g722_clip(dhigh + st->band[1].s_predictor, -16384, 16383);
        g722_update_high(&st->band[1], dhigh, ihigh);

        memmove(st->qmf_mem, st->qmf_mem + 2, 22 * sizeof(int16_t));
        st->qmf_mem[22] = (int16_t)(rlow + rhigh);
        st->qmf_mem[23] = (int16_t)(rlow - rhigh);
        int xout[2];
        g722_apply_qmf(st->qmf_mem, xout);
        out16k[2 * i]     = g722_clip_i16(xout[0] >> 11);
        out16k[2 * i + 1] = g722_clip_i16(xout[1] >> 11);
    }
}

/* -------------------- Daemon State & Synchronization -------------------- */
typedef struct {
    bool enabled;
    bool prefer_data;   /* Keep NAS data-centric while IMS voice is enabled. */
    bool sip_enabled;
    int  sip_port;
    int  rtp_port;
    char sip_user[32];
    char sip_pass[48];
    bool sip_lan_trust;
    bool bark_incoming;
    bool bark_missed;
    int  volume;        /* 0..100 */
    bool vm_enabled;    /* Built-in Web Voicemail / Auto-Answer */
    int  vm_ring_sec;   /* 0 = immediate DND voicemail, else 5..60 sec */
    int  vm_max_sec;    /* Max recording duration per message (15..180 sec) */
    char vm_carrier_num[32]; /* Optional carrier voicemail speed-dial */
} VoiceConfig;

typedef struct {
    char dir[8];      /* "in" | "out" */
    char number[40];
    char time[24];
    int  duration_sec;
    bool missed;
    bool voicemail;
    char rat[12];
} CallHistEntry;

typedef struct {
    char     id[32];
    char     number[40];
    char     time[24];
    int      duration_sec;
    uint32_t size;
    bool     read;
} VoicemailEntry;

enum {
    VM_PHASE_NONE      = 0,
    VM_PHASE_ANSWERING = 1,
    VM_PHASE_GREETING  = 2,
    VM_PHASE_RECORDING = 3,
};

#define WS_OUT_Q_CAP    32
#define WS_INLINE_BYTES 680

typedef struct {
    uint8_t  opcode;
    uint16_t len;
    uint8_t *heap_buf;
    uint8_t  inline_buf[WS_INLINE_BYTES];
} WsOutFrame;

typedef struct {
    bool            used;
    int              wake_pipe[2];
    pthread_mutex_t qlock;
    WsOutFrame      q[WS_OUT_Q_CAP];
    int             q_r;
    int             q_w;
    int             q_cnt;
} WsClient;

static volatile sig_atomic_t g_stop = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static VoiceConfig g_cfg;
static CallHistEntry g_hist[MAX_HIST_ITEMS];
static int g_hist_n = 0;
static VoicemailEntry g_vms[MAX_VM_ITEMS];
static int g_vm_n = 0;

/* Live Voicemail Session State (protected by g_vm_io_lock / g_lock) */
static pthread_mutex_t g_vm_io_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_vm_phase = VM_PHASE_NONE;
static uint64_t        g_vm_phase_ms = 0;
static uint32_t        g_vm_greet_sample = 0;
static uint32_t        g_vm_greet_file_rate = 16000;
static int16_t         g_vm_greet_prev_s = 0;
static FILE           *g_vm_greet_fp = NULL;
static FILE           *g_vm_rec_fp = NULL;
static uint32_t        g_vm_rec_bytes = 0;
static char            g_vm_cur_id[32] = "";
static char            g_vm_cur_num[40] = "";
static char            g_vm_tmp_path[160] = "";
static char            g_vm_fin_path[144] = "";

/* Live Modem & Call State (protected by g_lock) */
static bool     g_hal_ready = false;
static int      g_ims_registration_status = -1;
static bool     g_ims_registered = false;
static bool     g_ims_voice_full = false;
static bool     g_ims_sms_full = false;
static int      g_ims_reg_tech = -1;
static int      g_ims_voip_rat = -1;
static char     g_own_number[40] = "";
static char     g_last_error[128] = "";

static uint8_t  g_call_id = 0;
static uint8_t  g_qmi_state = 0;
static uint8_t  g_setup_answered_cid = 0;
static bool     g_dial_voip_pending = false;
static char     g_call_state[16] = "idle";
static char     g_call_dir[8] = "";
static char     g_remote_num[40] = "";
static char     g_call_rat[16] = "";
static time_t   g_call_ring_ts = 0;
static time_t   g_call_ans_ts = 0;
static bool     g_call_ever_answered = false;
static bool     g_call_local_ended = false;
static bool     g_bark_incoming_sent = false;
static volatile bool g_muted = false;
static uint64_t g_dtmf_stop_ms = 0;
static uint8_t  g_dtmf_call_id = 0;

/* QMI CCI Voice Client (via Qualcomm libqmi_cci.so + libqmiservices.so) & QRTR IMSA Socket */
typedef void *(*voice_get_service_obj_fn)(int32_t major, int32_t minor, int32_t tool_vers);
typedef int32_t (*qmi_idl_get_c_struct_len_fn)(void *svc_obj, uint32_t msg_type, uint16_t msg_id, uint32_t *c_struct_len);
typedef void (*qmi_client_ind_cb_fn)(void *user_handle, unsigned int msg_id, void *ind_buf, unsigned int ind_buf_len, void *ind_cb_data);
typedef int (*qmi_client_init_instance_fn)(void *svc_obj, unsigned int inst_id, qmi_client_ind_cb_fn ind_cb, void *ind_cb_data, void *os_params, unsigned int timeout_ms, void **user_handle);
typedef int (*qmi_client_send_msg_sync_fn)(void *user_handle, unsigned int msg_id, void *req_c_struct, unsigned int req_len, void *resp_c_struct, unsigned int resp_len, unsigned int timeout_ms);
typedef int (*qmi_client_send_raw_msg_sync_fn)(void *user_handle, unsigned int msg_id, void *req_buf, unsigned int req_len, void *resp_buf, unsigned int resp_len, unsigned int *resp_recv_len, unsigned int timeout_ms);
typedef int (*qmi_client_release_fn)(void *user_handle);

#define QCCI_IND_Q_CAP 16
typedef struct {
    uint16_t msg_id;
    uint16_t len;
    uint8_t  buf[1536];
} QcciIndItem;

static struct {
    void *dl_cci;
    void *dl_svc;
    void *dl_enc;
    voice_get_service_obj_fn         get_voice_obj;
    qmi_idl_get_c_struct_len_fn      get_struct_len;
    qmi_client_init_instance_fn      init_instance;
    qmi_client_send_msg_sync_fn      send_msg_sync;
    qmi_client_send_raw_msg_sync_fn  send_raw_sync;
    qmi_client_release_fn            release;
    bool                             syms_ok;

    void                            *voice_svc_obj;
    void                            *voice_clnt;
    uint64_t                         os_params[32]; /* 256B 8-byte aligned qmi_cci_os_signal_type */
    int                              ind_pipe[2];
    pthread_mutex_t                  ind_lock;
    QcciIndItem                      ind_q[QCCI_IND_Q_CAP];
    int                              ind_r, ind_w, ind_cnt;
} g_qcci = {
    .ind_pipe = { -1, -1 },
    .ind_lock = PTHREAD_MUTEX_INITIALIZER,
};

static int      g_qmi_imsa_fd = -1;
static uint32_t g_qmi_imsa_node = 0, g_qmi_imsa_port = 0;
static uint16_t g_qmi_imsa_txn = 1;

/* SIP / RTP State */
static int      g_sip_fd = -1;
static int      g_rtp_fd = -1;
static struct sockaddr_storage g_sip_reg_addr;
static socklen_t g_sip_reg_alen = 0;
static time_t   g_sip_reg_exp = 0;
static char     g_sip_reg_peer[96] = "";
static char     g_sip_nonce[36] = "";
static char     g_sip_prev_nonce[36] = "";
static time_t   g_sip_nonce_ts = 0;

/* Active SIP Call Dialog */
static enum { SIP_DLG_NONE = 0, SIP_DLG_UAC_RINGING, SIP_DLG_UAS_RINGING, SIP_DLG_ACTIVE } g_sip_dlg = SIP_DLG_NONE;
static char     g_sip_callid[128] = "";
static char     g_sip_from_hdr[256] = "";
static char     g_sip_to_hdr[256] = "";
static char     g_sip_via_hdr[320] = "";
static char     g_sip_cseq_hdr[64] = "";
static char     g_sip_local_tag[32] = "";
static char     g_sip_remote_uri[160] = "";
static uint32_t g_sip_cseq_num = 100;
static struct sockaddr_storage g_sip_dlg_addr;
static socklen_t g_sip_dlg_alen = 0;

static struct sockaddr_storage g_rtp_peer_addr;
static socklen_t g_rtp_peer_alen = 0;
static int      g_rtp_pt = 9; /* 9=G722 (16kHz HD), 8=PCMA, 0=PCMU */
static bool     g_rtp_marker_next = true;
static uint16_t g_rtp_seq = 1;
static uint32_t g_rtp_ts = 160;
static uint32_t g_rtp_ssrc = 0x55363050;
static uint32_t g_last_rfc2833_ts = 0xFFFFFFFFu;
static G722State g_g722_enc;

/* Uplink PCM Ring Buffer */
static pthread_mutex_t g_ul_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t  g_ul_ring[UL_RING_CAP];
static size_t   g_ul_r = 0, g_ul_w = 0, g_ul_cnt = 0;
static bool     g_ul_primed = false;

/* QAHW DSP Session (lock hierarchy: g_dsp_lock -> g_lock; never acquire g_dsp_lock while holding g_lock) */
static pthread_mutex_t g_dsp_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    void *dl;
    qahw_load_module_fn             load_module;
    qahw_unload_module_fn           unload_module;
    qahw_stream_open_fn             stream_open;
    qahw_stream_close_fn            stream_close;
    qahw_stream_start_fn            stream_start;
    qahw_stream_stop_fn             stream_stop;
    qahw_stream_standby_fn          stream_standby;
    qahw_stream_set_volume_fn       stream_set_volume;
    qahw_stream_set_mute_fn         stream_set_mute;
    qahw_stream_read_fn             stream_read;
    qahw_stream_write_fn            stream_write;
    qahw_stream_get_buffer_size_fn  stream_get_buf_sz;
    bool syms_ok;

    qahw_module_handle_t *mod;
    qahw_stream_handle_t *voice_hdl;
    volatile bool         running;
    pthread_t             rx_tid;
    pthread_t             tx_tid;
    bool                  rx_joined;
    bool                  tx_joined;
    volatile uint32_t     rx_hw_rate;
    volatile uint32_t     tx_hw_rate;
} g_dsp;

static WsClient g_ws[MAX_WS_CLIENTS];
static pthread_mutex_t g_ws_list_lock = PTHREAD_MUTEX_INITIALIZER;

/* -------------------- Small Helpers -------------------- */
static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void format_now(char out[24]) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, 24, "%Y-%m-%d %H:%M:%S", &tm);
}

static void gen_random_alnum(char *out, size_t n) {
    static const char cs[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    uint8_t rnd[64];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, rnd, sizeof(rnd)) < 0) {}
        close(fd);
    } else {
        uint64_t m = mono_ms();
        for (size_t i = 0; i < sizeof(rnd); i++) rnd[i] = (uint8_t)((m >> ((i & 7) * 8)) ^ (i * 37));
    }
    for (size_t i = 0; i + 1 < n && i < sizeof(rnd); i++)
        out[i] = cs[rnd[i] % (sizeof(cs) - 1)];
    out[n - 1] = '\0';
}

static void json_escape_into(const char *s, char *out, size_t cap) {
    size_t o = 0;
    if (!cap) return;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 2 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            if (o + 3 >= cap) break;
            out[o++] = '\\'; out[o++] = (char)*p;
        } else if (*p >= 0x20) {
            out[o++] = (char)*p;
        }
    }
    out[o] = '\0';
}

/* Quote/escape-aware zero-dependency JSON field extractors & object boundary scanner */
static const char *find_json_key_val(const char *j, const char *key) {
    if (!j || !key || !key[0]) return NULL;
    size_t klen = strlen(key);
    for (const char *p = j; *p; p++) {
        if (*p == '"') {
            const char *ks = p + 1;
            p++;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') break;
                p++;
            }
            if (!*p) break;
            size_t slen = (size_t)(p - ks);
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q == ':' && slen == klen && memcmp(ks, key, klen) == 0) {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                return q;
            }
        }
    }
    return NULL;
}

static const char *next_json_obj(const char *s, const char **end_out) {
    if (!s || !end_out) return NULL;
    bool in_str = false;
    int depth = 0;
    const char *start = NULL;
    for (const char *p = s; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == '"') in_str = false;
            continue;
        }
        if (*p == '"') {
            in_str = true;
        } else if (*p == '{') {
            if (depth == 0) start = p;
            depth++;
        } else if (*p == '}') {
            if (depth > 0) {
                depth--;
                if (depth == 0 && start) {
                    *end_out = p;
                    return start;
                }
            }
        }
    }
    return NULL;
}

static bool jget_str(const char *j, const char *key, char *out, size_t cap) {
    if (!j || !cap) return false;
    const char *p = find_json_key_val(j, key);
    if (!p || *p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') { out[o++] = '\n'; p++; continue; }
            if (*p == 'r') { out[o++] = '\r'; p++; continue; }
            if (*p == 't') { out[o++] = '\t'; p++; continue; }
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
    return true;
}

static bool jget_int(const char *j, const char *key, int *out) {
    const char *p = find_json_key_val(j, key);
    if (!p) return false;
    if (*p == '-' || isdigit((unsigned char)*p)) {
        *out = atoi(p);
        return true;
    }
    return false;
}

static bool jget_bool(const char *j, const char *key, bool *out) {
    const char *p = find_json_key_val(j, key);
    if (!p) return false;
    if (strncmp(p, "true", 4) == 0 || *p == '1') { *out = true; return true; }
    if (strncmp(p, "false", 5) == 0 || *p == '0') { *out = false; return true; }
    return false;
}

static void sanitize_phone_number(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in ? in : ""; *p && o + 1 < cap; p++) {
        if (isdigit((unsigned char)*p) || *p == '+' || *p == '*' || *p == '#')
            out[o++] = *p;
    }
    out[o] = '\0';
}

/* -------------------- Config, Call History & Voicemail Persistence -------------------- */
static void save_config_locked(void) {
    mkdir("/data/openwrt-custom/state", 0755);
    char eu[80], ep[112], evm[80];
    json_escape_into(g_cfg.sip_user, eu, sizeof(eu));
    json_escape_into(g_cfg.sip_pass, ep, sizeof(ep));
    json_escape_into(g_cfg.vm_carrier_num, evm, sizeof(evm));
    FILE *fp = fopen(VOICE_CFG_PATH ".tmp", "w");
    if (!fp) return;
    fprintf(fp,
            "{\n"
            "  \"enabled\": %s,\n"
            "  \"prefer_data\": %s,\n"
            "  \"sip_enabled\": %s,\n"
            "  \"sip_port\": %d,\n"
            "  \"rtp_port\": %d,\n"
            "  \"sip_user\": \"%s\",\n"
            "  \"sip_pass\": \"%s\",\n"
            "  \"sip_lan_trust\": %s,\n"
            "  \"bark_incoming\": %s,\n"
            "  \"bark_missed\": %s,\n"
            "  \"volume\": %d,\n"
            "  \"vm_enabled\": %s,\n"
            "  \"vm_ring_sec\": %d,\n"
            "  \"vm_max_sec\": %d,\n"
            "  \"vm_carrier_num\": \"%s\"\n"
            "}\n",
            g_cfg.enabled ? "true" : "false",
            g_cfg.prefer_data ? "true" : "false",
            g_cfg.sip_enabled ? "true" : "false",
            g_cfg.sip_port,
            g_cfg.rtp_port,
            eu, ep,
            g_cfg.sip_lan_trust ? "true" : "false",
            g_cfg.bark_incoming ? "true" : "false",
            g_cfg.bark_missed ? "true" : "false",
            g_cfg.volume,
            g_cfg.vm_enabled ? "true" : "false",
            g_cfg.vm_ring_sec,
            g_cfg.vm_max_sec,
            evm);
    fclose(fp);
    rename(VOICE_CFG_PATH ".tmp", VOICE_CFG_PATH);
}

static void load_config(void) {
    g_cfg.enabled = true;
    g_cfg.prefer_data = true;
    g_cfg.sip_enabled = true;
    g_cfg.sip_port = 5060;
    g_cfg.rtp_port = 16384;
    snprintf(g_cfg.sip_user, sizeof(g_cfg.sip_user), "1001");
    g_cfg.sip_pass[0] = '\0';
    g_cfg.sip_lan_trust = false;
    g_cfg.bark_incoming = true;
    g_cfg.bark_missed = true;
    g_cfg.volume = 85;
    g_cfg.vm_enabled = true;
    g_cfg.vm_ring_sec = 20;
    g_cfg.vm_max_sec = 60;
    g_cfg.vm_carrier_num[0] = '\0';

    bool need_save = false;
    FILE *fp = fopen(VOICE_CFG_PATH, "r");
    if (fp) {
        char buf[3072] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        buf[n] = '\0';
        fclose(fp);
        jget_bool(buf, "enabled", &g_cfg.enabled);
        jget_bool(buf, "prefer_data", &g_cfg.prefer_data);
        jget_bool(buf, "sip_enabled", &g_cfg.sip_enabled);
        jget_int(buf, "sip_port", &g_cfg.sip_port);
        jget_int(buf, "rtp_port", &g_cfg.rtp_port);
        jget_str(buf, "sip_user", g_cfg.sip_user, sizeof(g_cfg.sip_user));
        jget_str(buf, "sip_pass", g_cfg.sip_pass, sizeof(g_cfg.sip_pass));
        jget_bool(buf, "sip_lan_trust", &g_cfg.sip_lan_trust);
        jget_bool(buf, "bark_incoming", &g_cfg.bark_incoming);
        jget_bool(buf, "bark_missed", &g_cfg.bark_missed);
        jget_int(buf, "volume", &g_cfg.volume);
        jget_bool(buf, "vm_enabled", &g_cfg.vm_enabled);
        jget_int(buf, "vm_ring_sec", &g_cfg.vm_ring_sec);
        jget_int(buf, "vm_max_sec", &g_cfg.vm_max_sec);
        jget_str(buf, "vm_carrier_num", g_cfg.vm_carrier_num, sizeof(g_cfg.vm_carrier_num));
    }
    if (access(VOICE_PREFER_DATA_V2, F_OK) != 0) {
        g_cfg.prefer_data = true;
        mkdir("/data/openwrt-custom/state", 0755);
        FILE *mf = fopen(VOICE_PREFER_DATA_V2, "w");
        if (mf) fclose(mf);
        need_save = true;
    }
    if (g_cfg.sip_port < 1024 || g_cfg.sip_port > 65530) g_cfg.sip_port = 5060;
    if (g_cfg.rtp_port < 1024 || g_cfg.rtp_port > 65530) g_cfg.rtp_port = 16384;
    if (g_cfg.volume < 5) g_cfg.volume = 5;
    if (g_cfg.volume > 100) g_cfg.volume = 100;
    if (g_cfg.vm_ring_sec < 0) g_cfg.vm_ring_sec = 0;
    if (g_cfg.vm_ring_sec > 0 && g_cfg.vm_ring_sec < 5) g_cfg.vm_ring_sec = 5;
    if (g_cfg.vm_ring_sec > 60) g_cfg.vm_ring_sec = 60;
    if (g_cfg.vm_max_sec < 15) g_cfg.vm_max_sec = 15;
    if (g_cfg.vm_max_sec > 180) g_cfg.vm_max_sec = 180;
    if (g_cfg.sip_user[0] == '\0') snprintf(g_cfg.sip_user, sizeof(g_cfg.sip_user), "1001");
    if (g_cfg.sip_pass[0] == '\0') {
        gen_random_alnum(g_cfg.sip_pass, 11);
        need_save = true;
    }
    if (need_save)
        save_config_locked();
}

static void load_history(void) {
    g_hist_n = 0;
    FILE *fp = fopen(VOICE_HIST_PATH, "r");
    if (!fp) return;
    char *buf = calloc(1, 32768);
    if (!buf) { fclose(fp); return; }
    size_t n = fread(buf, 1, 32767, fp);
    buf[n] = '\0';
    fclose(fp);

    const char *p = buf, *end = NULL;
    while ((p = next_json_obj(p, &end)) != NULL && g_hist_n < MAX_HIST_ITEMS) {
        char item[512];
        size_t ilen = (size_t)(end - p + 1);
        if (ilen >= sizeof(item)) ilen = sizeof(item) - 1;
        memcpy(item, p, ilen);
        item[ilen] = '\0';

        CallHistEntry *e = &g_hist[g_hist_n];
        memset(e, 0, sizeof(*e));
        jget_str(item, "dir", e->dir, sizeof(e->dir));
        jget_str(item, "number", e->number, sizeof(e->number));
        jget_str(item, "time", e->time, sizeof(e->time));
        jget_int(item, "duration_sec", &e->duration_sec);
        jget_bool(item, "missed", &e->missed);
        jget_bool(item, "voicemail", &e->voicemail);
        jget_str(item, "rat", e->rat, sizeof(e->rat));
        if (e->number[0] != '\0' || e->time[0] != '\0')
            g_hist_n++;
        p = end + 1;
    }
    free(buf);
}

static void save_history_locked(void) {
    mkdir("/data/openwrt-custom/state", 0755);
    FILE *fp = fopen(VOICE_HIST_PATH ".tmp", "w");
    if (!fp) return;
    fprintf(fp, "[\n");
    for (int i = 0; i < g_hist_n; i++) {
        char en[80], et[48], er[32];
        json_escape_into(g_hist[i].number, en, sizeof(en));
        json_escape_into(g_hist[i].time, et, sizeof(et));
        json_escape_into(g_hist[i].rat, er, sizeof(er));
        fprintf(fp,
                "  {\"dir\":\"%s\",\"number\":\"%s\",\"time\":\"%s\",\"duration_sec\":%d,\"missed\":%s,\"voicemail\":%s,\"rat\":\"%s\"}%s\n",
                g_hist[i].dir[0] ? g_hist[i].dir : "in",
                en, et, g_hist[i].duration_sec,
                g_hist[i].missed ? "true" : "false",
                g_hist[i].voicemail ? "true" : "false",
                er, (i + 1 < g_hist_n) ? "," : "");
    }
    fprintf(fp, "]\n");
    fclose(fp);
    rename(VOICE_HIST_PATH ".tmp", VOICE_HIST_PATH);
}

static void append_history_ext_locked(const char *dir, const char *num, int dur, bool missed, bool vm, const char *rat) {
    if (g_hist_n >= MAX_HIST_ITEMS) g_hist_n = MAX_HIST_ITEMS - 1;
    if (g_hist_n > 0)
        memmove(&g_hist[1], &g_hist[0], (size_t)g_hist_n * sizeof(CallHistEntry));
    memset(&g_hist[0], 0, sizeof(CallHistEntry));
    snprintf(g_hist[0].dir, sizeof(g_hist[0].dir), "%s", dir ? dir : "in");
    snprintf(g_hist[0].number, sizeof(g_hist[0].number), "%s", (num && num[0]) ? num : "未知号码");
    format_now(g_hist[0].time);
    g_hist[0].duration_sec = dur >= 0 ? dur : 0;
    g_hist[0].missed = missed;
    g_hist[0].voicemail = vm;
    snprintf(g_hist[0].rat, sizeof(g_hist[0].rat), "%s", (rat && rat[0]) ? rat : "VoNR");
    g_hist_n++;
    save_history_locked();
}

/* -------------------- Voicemail Index & 16kHz WAV Recording Engine -------------------- */
static void save_voicemails_locked(void) {
    mkdir("/data/openwrt-custom/state", 0755);
    mkdir(VM_DIR_PATH, 0755);
    FILE *fp = fopen(VM_INDEX_PATH ".tmp", "w");
    if (!fp) return;
    fprintf(fp, "[\n");
    for (int i = 0; i < g_vm_n; i++) {
        char eid[64], enum_s[80], et[48];
        json_escape_into(g_vms[i].id, eid, sizeof(eid));
        json_escape_into(g_vms[i].number, enum_s, sizeof(enum_s));
        json_escape_into(g_vms[i].time, et, sizeof(et));
        fprintf(fp,
                "  {\"id\":\"%s\",\"number\":\"%s\",\"time\":\"%s\",\"duration_sec\":%d,\"size\":%u,\"read\":%s}%s\n",
                eid, enum_s, et, g_vms[i].duration_sec, g_vms[i].size,
                g_vms[i].read ? "true" : "false",
                (i + 1 < g_vm_n) ? "," : "");
    }
    fprintf(fp, "]\n");
    fclose(fp);
    rename(VM_INDEX_PATH ".tmp", VM_INDEX_PATH);
}

static void load_voicemails(void) {
    g_vm_n = 0;
    mkdir("/data/openwrt-custom/state", 0755);
    mkdir(VM_DIR_PATH, 0755);
    FILE *fp = fopen(VM_INDEX_PATH, "r");
    if (!fp) return;
    char *buf = calloc(1, 32768);
    if (!buf) { fclose(fp); return; }
    size_t n = fread(buf, 1, 32767, fp);
    buf[n] = '\0';
    fclose(fp);

    const char *p = buf, *end = NULL;
    while ((p = next_json_obj(p, &end)) != NULL && g_vm_n < MAX_VM_ITEMS) {
        char item[512];
        size_t ilen = (size_t)(end - p + 1);
        if (ilen >= sizeof(item)) ilen = sizeof(item) - 1;
        memcpy(item, p, ilen);
        item[ilen] = '\0';

        VoicemailEntry e;
        memset(&e, 0, sizeof(e));
        int sz_i = 0;
        jget_str(item, "id", e.id, sizeof(e.id));
        jget_str(item, "number", e.number, sizeof(e.number));
        jget_str(item, "time", e.time, sizeof(e.time));
        jget_int(item, "duration_sec", &e.duration_sec);
        if (jget_int(item, "size", &sz_i) && sz_i > 0) e.size = (uint32_t)sz_i;
        jget_bool(item, "read", &e.read);

        if (e.id[0] != '\0') {
            char wpath[160];
            snprintf(wpath, sizeof(wpath), "%s/%s.wav", VM_DIR_PATH, e.id);
            struct stat st;
            if (stat(wpath, &st) == 0 && st.st_size > 44) {
                e.size = (uint32_t)st.st_size;
                g_vms[g_vm_n++] = e;
            }
        }
        p = end + 1;
    }
    free(buf);
}

static int count_unread_voicemails_locked(void) {
    int u = 0;
    for (int i = 0; i < g_vm_n; i++) {
        if (!g_vms[i].read) u++;
    }
    return u;
}

static void write_wav_hdr_16k16m(FILE *fp, uint32_t pcm_bytes) {
    if (!fp) return;
    uint8_t h[44];
    uint32_t riff_sz = 36u + pcm_bytes;
    uint32_t fmt_sz  = 16u;
    uint16_t afmt    = 1u;
    uint16_t ch      = 1u;
    uint32_t srate   = (uint32_t)PCM_RATE;       /* 16000 Hz */
    uint32_t brate   = (uint32_t)(PCM_RATE * 2); /* 32000 B/s */
    uint16_t align   = 2u;
    uint16_t bps     = 16u;
    memcpy(h + 0,  "RIFF", 4);
    memcpy(h + 4,  &riff_sz, 4);
    memcpy(h + 8,  "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    memcpy(h + 16, &fmt_sz, 4);
    memcpy(h + 20, &afmt, 2);
    memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &srate, 4);
    memcpy(h + 28, &brate, 4);
    memcpy(h + 32, &align, 2);
    memcpy(h + 34, &bps, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &pcm_bytes, 4);
    fseek(fp, 0, SEEK_SET);
    fwrite(h, 1, 44, fp);
    fflush(fp);
}

static void wake_screen_ui_proc(void) {
    DIR *dp = opendir("/proc");
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char cpath[300];
        snprintf(cpath, sizeof(cpath), "/proc/%s/cmdline", de->d_name);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[256];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        for (ssize_t i = 0; i < n; i++) if (buf[i] == '\0') buf[i] = ' ';
        buf[n] = '\0';
        if (strstr(buf, "u60-screen-ui") != NULL) {
            pid_t p = (pid_t)atoi(de->d_name);
            if (p > 1) kill(p, SIGUSR1);
        }
    }
    closedir(dp);
}

static void trigger_bark_call(const char *kind, const char *num, int dur_sec, const char *call_ts) {
    char safe[48], dstr[16], tstr[32];
    sanitize_phone_number(num, safe, sizeof(safe));
    if (safe[0] == '\0') snprintf(safe, sizeof(safe), "未知号码");
    snprintf(dstr, sizeof(dstr), "%d", dur_sec > 0 ? dur_sec : 0);
    snprintf(tstr, sizeof(tstr), "%s", (call_ts && call_ts[0]) ? call_ts : "");
    if (kind && strcmp(kind, "missed") == 0) {
        int inf = open("/tmp/.u60-bark-mc-inflight", O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (inf >= 0) {
            if (tstr[0]) { ssize_t _w = write(inf, tstr, strlen(tstr)); (void)_w; }
            close(inf);
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        execl("/usr/bin/ucode", "ucode", "/usr/sbin/u60-bark", "push-call", kind, safe, dstr, tstr, (char *)NULL);
        _exit(0);
    }
}

static void vm_open_recording_file(const char *caller_num) {
    pthread_mutex_lock(&g_vm_io_lock);
    if (g_vm_rec_fp) { fclose(g_vm_rec_fp); g_vm_rec_fp = NULL; }
    if (g_vm_greet_fp) { fclose(g_vm_greet_fp); g_vm_greet_fp = NULL; }

    mkdir("/data/openwrt-custom/state", 0755);
    mkdir(VM_DIR_PATH, 0755);
    char r4[6];
    gen_random_alnum(r4, sizeof(r4));
    snprintf(g_vm_cur_id, sizeof(g_vm_cur_id), "vm_%lu_%s", (unsigned long)time(NULL), r4);
    snprintf(g_vm_cur_num, sizeof(g_vm_cur_num), "%s", (caller_num && caller_num[0]) ? caller_num : "未知号码");
    snprintf(g_vm_fin_path, sizeof(g_vm_fin_path), "%s/%s.wav", VM_DIR_PATH, g_vm_cur_id);
    snprintf(g_vm_tmp_path, sizeof(g_vm_tmp_path), "%s.tmp", g_vm_fin_path);

    g_vm_rec_bytes = 0;
    g_vm_greet_sample = 0;
    g_vm_greet_file_rate = PCM_RATE;
    g_vm_greet_prev_s = 0;
    g_vm_greet_fp = fopen(VM_GREET_PATH, "rb");
    if (g_vm_greet_fp) {
        /* Inspect 44-byte standard WAV header so legacy 8kHz & native 16kHz greeting.wav both play cleanly */
        uint8_t wh[44];
        if (fread(wh, 1, 44, g_vm_greet_fp) == 44 && memcmp(wh, "RIFF", 4) == 0) {
            uint32_t sr = (uint32_t)wh[24] | ((uint32_t)wh[25] << 8) | ((uint32_t)wh[26] << 16) | ((uint32_t)wh[27] << 24);
            if (sr == 8000u || sr == 16000u) g_vm_greet_file_rate = sr;
        } else {
            fseek(g_vm_greet_fp, 44, SEEK_SET);
        }
    }
    g_vm_rec_fp = fopen(g_vm_tmp_path, "wb");
    if (g_vm_rec_fp)
        write_wav_hdr_16k16m(g_vm_rec_fp, 0);
    pthread_mutex_unlock(&g_vm_io_lock);
}

static int vm_close_and_commit_locked(const char *rat_str) {
    uint32_t pcm_bytes = 0;
    char id_cp[32], num_cp[40], tmp_cp[160], fin_cp[144];

    pthread_mutex_lock(&g_vm_io_lock);
    if (g_vm_greet_fp) { fclose(g_vm_greet_fp); g_vm_greet_fp = NULL; }
    pcm_bytes = g_vm_rec_bytes;
    snprintf(id_cp, sizeof(id_cp), "%s", g_vm_cur_id);
    snprintf(num_cp, sizeof(num_cp), "%s", g_vm_cur_num);
    snprintf(tmp_cp, sizeof(tmp_cp), "%s", g_vm_tmp_path);
    snprintf(fin_cp, sizeof(fin_cp), "%s", g_vm_fin_path);
    if (g_vm_rec_fp) {
        write_wav_hdr_16k16m(g_vm_rec_fp, pcm_bytes);
        fclose(g_vm_rec_fp);
        g_vm_rec_fp = NULL;
    }
    g_vm_rec_bytes = 0;
    g_vm_cur_id[0] = '\0';
    pthread_mutex_unlock(&g_vm_io_lock);

    g_vm_phase = VM_PHASE_NONE;
    g_vm_phase_ms = 0;

    if (id_cp[0] == '\0' || tmp_cp[0] == '\0')
        return 0;

    /* Discard empty hangup shorter than 0.6s (19200 bytes @ 16kHz 16-bit mono) */
    if (pcm_bytes < (uint32_t)(PCM_RATE * 2 * 6 / 10)) {
        unlink(tmp_cp);
        return 0;
    }

    if (rename(tmp_cp, fin_cp) != 0) {
        unlink(tmp_cp);
        return 0;
    }

    int dur_s = (int)((pcm_bytes + (uint32_t)PCM_RATE) / (uint32_t)(PCM_RATE * 2));
    if (dur_s < 1) dur_s = 1;

    /* Prune oldest voicemail WAV file if exceeding MAX_VM_ITEMS */
    while (g_vm_n >= MAX_VM_ITEMS) {
        char old_wav[160];
        snprintf(old_wav, sizeof(old_wav), "%s/%s.wav", VM_DIR_PATH, g_vms[g_vm_n - 1].id);
        unlink(old_wav);
        g_vm_n--;
    }
    if (g_vm_n > 0)
        memmove(&g_vms[1], &g_vms[0], (size_t)g_vm_n * sizeof(VoicemailEntry));

    memset(&g_vms[0], 0, sizeof(VoicemailEntry));
    snprintf(g_vms[0].id, sizeof(g_vms[0].id), "%s", id_cp);
    snprintf(g_vms[0].number, sizeof(g_vms[0].number), "%s", num_cp[0] ? num_cp : "未知号码");
    format_now(g_vms[0].time);
    g_vms[0].duration_sec = dur_s;
    g_vms[0].size = 44u + pcm_bytes;
    g_vms[0].read = false;
    g_vm_n++;
    save_voicemails_locked();

    if (g_cfg.bark_missed)
        trigger_bark_call("voicemail", g_vms[0].number, dur_s, g_vms[0].time);
    (void)rat_str;
    return dur_s;
}

static void vm_abort_discard(void) {
    pthread_mutex_lock(&g_vm_io_lock);
    if (g_vm_greet_fp) { fclose(g_vm_greet_fp); g_vm_greet_fp = NULL; }
    if (g_vm_rec_fp)   { fclose(g_vm_rec_fp);   g_vm_rec_fp = NULL; }
    if (g_vm_tmp_path[0]) unlink(g_vm_tmp_path);
    g_vm_rec_bytes = 0;
    g_vm_cur_id[0] = '\0';
    pthread_mutex_unlock(&g_vm_io_lock);
    g_vm_phase = VM_PHASE_NONE;
    g_vm_phase_ms = 0;
}

/* Fill 20ms (320 samples @ 16kHz) of synthesized voicemail chime + prompt beep ("叮咚—嘟——")
 * Returns true while greeting is still playing, false once greeting finishes -> transitions to RECORDING! */
static bool vm_fill_greeting_20ms(int16_t out[PCM_FRAME_SAMPLES]) {
    pthread_mutex_lock(&g_vm_io_lock);
    if (g_vm_greet_fp) {
        if (g_vm_greet_file_rate == 8000u) {
            int16_t tmp8[160];
            size_t nr = fread(tmp8, sizeof(int16_t), 160, g_vm_greet_fp);
            if (nr > 0) {
                if (nr < 160)
                    memset(tmp8 + nr, 0, (160 - nr) * sizeof(int16_t));
                int16_t prev = g_vm_greet_prev_s;
                for (int i = 0; i < 160; i++) {
                    int16_t cur = tmp8[i];
                    out[2 * i]     = (int16_t)(((int32_t)prev + (int32_t)cur) >> 1);
                    out[2 * i + 1] = cur;
                    prev = cur;
                }
                g_vm_greet_prev_s = prev;
                pthread_mutex_unlock(&g_vm_io_lock);
                return true;
            }
        } else {
            size_t nr = fread(out, sizeof(int16_t), PCM_FRAME_SAMPLES, g_vm_greet_fp);
            if (nr > 0) {
                if (nr < PCM_FRAME_SAMPLES)
                    memset(out + nr, 0, (PCM_FRAME_SAMPLES - nr) * sizeof(int16_t));
                pthread_mutex_unlock(&g_vm_io_lock);
                return true;
            }
        }
        fclose(g_vm_greet_fp);
        g_vm_greet_fp = NULL;
    }

    /* Built-in 2.35s pleasant 3-chime + classic answering-machine 880 Hz beep @ 16000 Hz (37600 samples):
     *   0.00..0.30s: Silence settle (4800 samples)
     *   0.30..0.52s: Note C5 523.25 Hz (3520 samples)
     *   0.52..0.74s: Note E5 659.25 Hz (3520 samples)
     *   0.74..1.02s: Note G5 783.99 Hz (4480 samples)
     *   1.02..1.40s: Brief pause (6080 samples)
     *   1.40..2.15s: Answering-machine Beep 880.0 Hz ("嘟——", 12000 samples)
     *   2.15..2.35s: Clean tail before recording (3200 samples) */
    const uint32_t total_samples = 37600u;
    uint32_t s0 = g_vm_greet_sample;
    if (s0 >= total_samples) {
        pthread_mutex_unlock(&g_vm_io_lock);
        memset(out, 0, PCM_FRAME_BYTES);
        return false;
    }
    for (int i = 0; i < PCM_FRAME_SAMPLES; i++) {
        uint32_t idx = s0 + (uint32_t)i;
        float freq = 0.0f;
        uint32_t seg_start = 0, seg_len = 0;
        float amp = 0.0f;
        if (idx >= 4800u && idx < 8320u)        { freq = 523.25f; seg_start = 4800u;  seg_len = 3520u;  amp = 9500.0f; }
        else if (idx >= 8320u && idx < 11840u)  { freq = 659.25f; seg_start = 8320u;  seg_len = 3520u;  amp = 9500.0f; }
        else if (idx >= 11840u && idx < 16320u) { freq = 783.99f; seg_start = 11840u; seg_len = 4480u;  amp = 10000.0f; }
        else if (idx >= 22400u && idx < 34400u) { freq = 880.00f; seg_start = 22400u; seg_len = 12000u; amp = 12000.0f; }

        if (freq > 0.0f && seg_len > 0) {
            uint32_t k = idx - seg_start;
            float env = 1.0f;
            if (k < 400u) env = (float)k / 400.0f;
            else if (seg_len - k < 640u) env = (float)(seg_len - k) / 640.0f;
            /* Subtle exponential chime decay on first 3 notes */
            if (freq < 820.0f) env *= expf(-1.6f * (float)k / (float)seg_len);
            float t = (float)k / (float)PCM_RATE;
            float v = sinf(2.0f * (float)M_PI * freq * t) * amp * env;
            if (freq < 820.0f)
                v += sinf(4.0f * (float)M_PI * freq * t) * (amp * 0.14f) * env;
            if (v > 32000.0f) v = 32000.0f;
            if (v < -32000.0f) v = -32000.0f;
            out[i] = (int16_t)v;
        } else {
            out[i] = 0;
        }
    }
    g_vm_greet_sample = s0 + PCM_FRAME_SAMPLES;
    bool more = (g_vm_greet_sample < total_samples);
    pthread_mutex_unlock(&g_vm_io_lock);
    return more;
}

static void vm_write_rx_pcm_20ms(const uint8_t *pcm_bytes, size_t len) {
    if (g_vm_phase != VM_PHASE_RECORDING) return;
    pthread_mutex_lock(&g_vm_io_lock);
    if (g_vm_rec_fp && len > 0) {
        size_t nw = fwrite(pcm_bytes, 1, len, g_vm_rec_fp);
        if (nw > 0) g_vm_rec_bytes += (uint32_t)nw;
    }
    pthread_mutex_unlock(&g_vm_io_lock);
}

/* Forward declarations */
static void ws_broadcast_json(const char *json_str);
static void sip_on_modem_state_change_locked(uint8_t prev_qmi, uint8_t new_qmi);
static void dsp_start_session(void);
static void dsp_stop_session(void);

static int count_ws_clients(void) {
    int c = 0;
    pthread_mutex_lock(&g_ws_list_lock);
    for (int i = 0; i < MAX_WS_CLIENTS; i++)
        if (g_ws[i].used) c++;
    pthread_mutex_unlock(&g_ws_list_lock);
    return c;
}

static const char *current_wwan_ims_rat(void) {
    static uint64_t s_last_ms = 0;
    static const char *s_cached = "5G VoNR";
    uint64_t now = mono_ms();
    if (now - s_last_ms < 2000ULL)
        return s_cached;
    s_last_ms = now;
    FILE *fp = fopen("/tmp/u60-state.json", "r");
    if (!fp) return s_cached;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n > 0) {
        buf[n] = '\0';
        const char *m = strstr(buf, "\"modem\"");
        const char *r = strstr(m ? m : buf, "\"rat\":\"");
        if (r) {
            r += 7;
            if (strncmp(r, "4G", 2) == 0 || strncmp(r, "LTE", 3) == 0)
                s_cached = "VoLTE";
            else if (strncmp(r, "5G", 2) == 0 || strncmp(r, "NR", 2) == 0)
                s_cached = "5G VoNR";
        }
    }
    return s_cached;
}

static const char *ims_voice_access(void) {
    /* IMSA voice service access (imsa_service_rat_enum_v01: 0=WLAN, 1=WWAN, 2=IWLAN)
     * takes precedence over generic registration access. Distinguish 5G VoNR vs 4G VoLTE on WWAN. */
    int access = g_ims_voip_rat >= 0 ? g_ims_voip_rat : g_ims_reg_tech;
    if (access == 0 || access == 2) return "VoWiFi";
    if (access == 4) return "5G VoNR";
    if (access == 3) return "VoLTE";
    return current_wwan_ims_rat();
}

static void build_state_json_locked(char *buf, size_t cap, bool include_secret_and_hist) {
    time_t now = time(NULL);
    bool sip_reg = (g_sip_reg_exp > now && g_sip_reg_alen > 0);
    int dur = (g_qmi_state == QMI_CALL_STATE_CONVERSATION && g_call_ans_ts > 0 && now >= g_call_ans_ts)
              ? (int)(now - g_call_ans_ts) : 0;
    const char *ims_tech = !g_cfg.enabled ? "已关闭" :
                           (g_ims_voice_full ? ims_voice_access() :
                           (g_ims_registered ? "IMS仅短信" : "CS/未注册"));

    char e_own[80], e_rem[80], e_peer[128], e_user[80], e_pass[112], e_vmnum[80], e_err[192];
    json_escape_into(g_own_number, e_own, sizeof(e_own));
    json_escape_into(g_remote_num, e_rem, sizeof(e_rem));
    json_escape_into(sip_reg ? g_sip_reg_peer : "", e_peer, sizeof(e_peer));
    json_escape_into(g_cfg.sip_user, e_user, sizeof(e_user));
    json_escape_into(g_cfg.sip_pass, e_pass, sizeof(e_pass));
    json_escape_into(g_cfg.vm_carrier_num, e_vmnum, sizeof(e_vmnum));
    json_escape_into(g_last_error, e_err, sizeof(e_err));

    int wsc = count_ws_clients();
    int vm_unread = count_unread_voicemails_locked();
    bool vm_act = (g_vm_phase != VM_PHASE_NONE);

    int off = snprintf(buf, cap,
        "{"
        "\"ok\":true,"
        "\"enabled\":%s,"
        "\"prefer_data\":%s,"
        "\"hal_ready\":%s,"
        "\"ims_registration_status\":%d,"
        "\"ims_registered\":%s,"
        "\"ims_voice_full\":%s,"
        "\"ims_sms_full\":%s,"
        "\"ims_tech\":\"%s\","
        "\"own_number\":\"%s\","
        "\"call_state\":\"%s\","
        "\"call_id\":%u,"
        "\"call_dir\":\"%s\","
        "\"remote_number\":\"%s\","
        "\"call_rat\":\"%s\","
        "\"call_duration\":%d,"
        "\"muted\":%s,"
        "\"volume\":%d,"
        "\"sip_enabled\":%s,"
        "\"sip_port\":%d,"
        "\"rtp_port\":%d,"
        "\"sip_user\":\"%s\","
        "\"sip_lan_trust\":%s,"
        "\"sip_registered\":%s,"
        "\"sip_peer\":\"%s\","
        "\"bark_incoming\":%s,"
        "\"bark_missed\":%s,"
        "\"vm_enabled\":%s,"
        "\"vm_ring_sec\":%d,"
        "\"vm_max_sec\":%d,"
        "\"vm_carrier_num\":\"%s\","
        "\"vm_active\":%s,"
        "\"vm_phase\":%d,"
        "\"vm_unread\":%d,"
        "\"vm_total\":%d,"
        "\"last_error\":\"%s\","
        "\"https_ready\":%s,"
        "\"ws_clients\":%d,"
        "\"audio_rate\":%d,"
        "\"dsp_rx_rate\":%u,"
        "\"dsp_tx_rate\":%u",
        g_cfg.enabled ? "true" : "false",
        g_cfg.prefer_data ? "true" : "false",
        g_hal_ready ? "true" : "false",
        g_ims_registration_status,
        g_ims_registered ? "true" : "false",
        g_ims_voice_full ? "true" : "false",
        g_ims_sms_full ? "true" : "false",
        ims_tech,
        e_own,
        g_cfg.enabled ? g_call_state : "disabled",
        (unsigned)g_call_id,
        g_call_dir,
        e_rem,
        g_call_rat,
        dur,
        g_muted ? "true" : "false",
        g_cfg.volume,
        g_cfg.sip_enabled ? "true" : "false",
        g_cfg.sip_port,
        g_cfg.rtp_port,
        e_user,
        g_cfg.sip_lan_trust ? "true" : "false",
        sip_reg ? "true" : "false",
        e_peer,
        g_cfg.bark_incoming ? "true" : "false",
        g_cfg.bark_missed ? "true" : "false",
        g_cfg.vm_enabled ? "true" : "false",
        g_cfg.vm_ring_sec,
        g_cfg.vm_max_sec,
        e_vmnum,
        vm_act ? "true" : "false",
        g_vm_phase,
        vm_unread,
        g_vm_n,
        e_err,
        g_tls.ready ? "true" : "false",
        wsc,
        PCM_RATE,
        (unsigned)g_dsp.rx_hw_rate,
        (unsigned)g_dsp.tx_hw_rate);

    if (include_secret_and_hist && (size_t)off + 256 < cap) {
        off += snprintf(buf + off, cap - (size_t)off, ",\"sip_pass\":\"%s\",\"voicemails\":[", e_pass);
        for (int i = 0; i < g_vm_n && (size_t)off + 240 < cap; i++) {
            char eid[64], en[80], et[48];
            json_escape_into(g_vms[i].id, eid, sizeof(eid));
            json_escape_into(g_vms[i].number, en, sizeof(en));
            json_escape_into(g_vms[i].time, et, sizeof(et));
            off += snprintf(buf + off, cap - (size_t)off,
                "%s{\"id\":\"%s\",\"number\":\"%s\",\"time\":\"%s\",\"duration_sec\":%d,\"size\":%u,\"read\":%s}",
                (i > 0) ? "," : "",
                eid, en, et, g_vms[i].duration_sec, g_vms[i].size,
                g_vms[i].read ? "true" : "false");
        }
        off += snprintf(buf + off, cap - (size_t)off, "],\"history\":[");
        for (int i = 0; i < g_hist_n && (size_t)off + 200 < cap; i++) {
            char en[80], et[48], er[32];
            json_escape_into(g_hist[i].number, en, sizeof(en));
            json_escape_into(g_hist[i].time, et, sizeof(et));
            json_escape_into(g_hist[i].rat, er, sizeof(er));
            off += snprintf(buf + off, cap - (size_t)off,
                "%s{\"dir\":\"%s\",\"number\":\"%s\",\"time\":\"%s\",\"duration_sec\":%d,\"missed\":%s,\"voicemail\":%s,\"rat\":\"%s\"}",
                (i > 0) ? "," : "",
                g_hist[i].dir, en, et, g_hist[i].duration_sec,
                g_hist[i].missed ? "true" : "false",
                g_hist[i].voicemail ? "true" : "false", er);
        }
        if ((size_t)off + 4 < cap) off += snprintf(buf + off, cap - (size_t)off, "]");
    }
    if ((size_t)off + 3 < cap) snprintf(buf + off, cap - (size_t)off, "}\n");
}

static volatile bool g_voice_wl_active = false;
static uint64_t g_voice_wl_hold_until_ms = 0;

static void sysfs_write_short(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t r = write(fd, val, strlen(val));
        (void)r;
        close(fd);
    }
}

static void voice_acquire_wakelock_now(void) {
    sysfs_write_short("/sys/power/wake_lock", "u60_voice_call\n");
    sysfs_write_short("/sys/power/autosleep", "off\n");
    g_voice_wl_active = true;
}

static void voice_sync_wakelock_locked(uint64_t now_ms) {
    bool call_busy = (g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) ||
                     (g_vm_phase != VM_PHASE_NONE) || g_dial_voip_pending;
    if (call_busy) {
        g_voice_wl_hold_until_ms = now_ms + 5000ULL;
        if (!g_voice_wl_active)
            voice_acquire_wakelock_now();
    } else if (g_voice_wl_active) {
        if (g_voice_wl_hold_until_ms == 0)
            g_voice_wl_hold_until_ms = now_ms + 5000ULL;
        if (now_ms >= g_voice_wl_hold_until_ms) {
            g_voice_wl_active = false;
            g_voice_wl_hold_until_ms = 0;
            sysfs_write_short("/sys/power/wake_unlock", "u60_voice_call\n");
        }
    }
}

static void publish_state_locked(bool push_ws) {
    voice_sync_wakelock_locked(mono_ms());
    char pub[3072];
    build_state_json_locked(pub, sizeof(pub), false);
    FILE *fp = fopen(VOICE_STATE_PATH ".tmp", "w");
    if (fp) {
        fputs(pub, fp);
        fclose(fp);
        rename(VOICE_STATE_PATH ".tmp", VOICE_STATE_PATH);
    }
    if (push_ws)
        ws_broadcast_json(pub);
}

/* -------------------- Uplink Jitter Ring Buffer & Downlink Fanout -------------------- */
/* PT 0/8/9 all use one octet per 8 kHz RTP tick. Keep encoded audio
 * until playout so a duplicate or reordered packet cannot advance G.722.
 * g_ul_lock protects this window and decoder. Never take g_lock under it. */
#define RTP_WINDOW 2048u /* power of two, including across uint32_t wrap */
#define RTP_MAX_SPAN (12 * RTP_PAYLOAD_20MS)
static struct {
    uint32_t ssrc, head;
    int span, pt;
    bool known, started, waited;
    uint8_t data[RTP_WINDOW], valid[RTP_WINDOW];
    int16_t prev;
    G722State decoder;
} rx_rtp;

static void rtp_rx_reset(void) {
    pthread_mutex_lock(&g_ul_lock);
    memset(&rx_rtp, 0, sizeof(rx_rtp));
    pthread_mutex_unlock(&g_ul_lock);
}

static void rtp_rx_push(uint32_t ssrc, uint32_t ts, int pt, const uint8_t *src, size_t len) {
    if (!len || len > RTP_WINDOW) return;
    pthread_mutex_lock(&g_ul_lock);
    int32_t off = (int32_t)(ts - rx_rtp.head);
    if (!rx_rtp.known || rx_rtp.ssrc != ssrc || rx_rtp.pt != pt ||
        off > RTP_MAX_SPAN - (int)len) {
        /* New stream, long silence or stalled consumer. Bound latency. */
        memset(&rx_rtp, 0, sizeof(rx_rtp));
        rx_rtp.known = true;
        rx_rtp.ssrc = ssrc;
        rx_rtp.pt = pt;
        rx_rtp.head = ts;
        g722_state_init(&rx_rtp.decoder);
        off = 0;
    }
    if (!rx_rtp.started && off < 0 && off >= -2 * RTP_PAYLOAD_20MS &&
        rx_rtp.span - off <= RTP_MAX_SPAN) {
        rx_rtp.head = ts;
        rx_rtp.span -= off;
        off = 0;
    }
    /* Clip the already played prefix. The first arrival owns overlapping ticks. */
    if (off > -(int32_t)len) {
        for (size_t i = off < 0 ? (size_t)-off : 0; i < len; ++i) {
            unsigned pos = (ts + i) & (RTP_WINDOW - 1);
            if (!rx_rtp.valid[pos]) {
                rx_rtp.data[pos] = src[i];
                rx_rtp.valid[pos] = 1;
            }
        }
        if (off + (int)len > rx_rtp.span) rx_rtp.span = off + (int)len;
    }
    pthread_mutex_unlock(&g_ul_lock);
}

/* Called on the 20 ms TX clock. Wait at most one tick for initial lookahead.
 * A missing interval stays silent rather than moving future speech forward. */
static bool rtp_rx_pop_locked(int16_t *out) {
    if (!rx_rtp.known) return false;
    if (!rx_rtp.waited && ((!rx_rtp.started && rx_rtp.span < 2 * RTP_PAYLOAD_20MS) ||
                           rx_rtp.span <= 0)) {
        rx_rtp.waited = true;
        memset(out, 0, PCM_FRAME_BYTES);
        return true;
    }
    rx_rtp.started = true;
    for (int i = 0; i < RTP_PAYLOAD_20MS; ) {
        unsigned pos = (rx_rtp.head + i) & (RTP_WINDOW - 1);
        if (!rx_rtp.valid[pos]) {
            out[2*i] = out[2*i + 1] = 0;
            rx_rtp.prev = 0;
            ++i;
            continue;
        }
        if (rx_rtp.pt == 9) {
            int n = 1;
            while (i+n < RTP_PAYLOAD_20MS && pos+n < RTP_WINDOW && rx_rtp.valid[pos+n]) ++n;
            g722_decode_64k(&rx_rtp.decoder, out + 2*i, rx_rtp.data + pos, n);
            memset(rx_rtp.valid + pos, 0, n);
            i += n;
        } else {
            uint8_t code = rx_rtp.data[pos];
            int16_t cur = rx_rtp.pt == 8 ? alaw_to_pcm16(code) : ulaw_to_pcm16(code);
            out[2*i] = (int16_t)(((int32_t)rx_rtp.prev + cur) >> 1);
            out[2*i + 1] = rx_rtp.prev = cur;
            rx_rtp.valid[pos] = 0;
            ++i;
        }
    }
    rx_rtp.head += RTP_PAYLOAD_20MS;
    rx_rtp.span -= RTP_PAYLOAD_20MS;
    if (rx_rtp.span == 0) rx_rtp.waited = false;
    if (rx_rtp.span <= -RTP_MAX_SPAN) rx_rtp.known = false;
    return true;
}

/* 23-tap Hamming-windowed halfband FIR, Q15, DC gain 1. Filter before
 * decimating G.711 to avoid folding wideband energy into telephone audio. */
static int16_t g_dl_history[22];
static void g711_encode_20ms(uint8_t *dst, const int16_t *pcm, int pt) {
    static const int coeff[] = { -76, 178, -521, 1266, -2931, 10259 };
    int16_t x[22 + PCM_FRAME_SAMPLES];
    memcpy(x, g_dl_history, sizeof(g_dl_history));
    memcpy(x + 22, pcm, PCM_FRAME_BYTES);
    for (int i = 0; i < RTP_PAYLOAD_20MS; ++i) {
        const int16_t *p = x + 2*i;
        int32_t sum = 16418 * p[11];
        for (int j = 0; j < 6; ++j)
            sum += coeff[j] * (p[2*j] + p[22-2*j]);
        int16_t s = g722_clip_i16((sum + 16384) >> 15);
        dst[i] = pt == 8 ? pcm16_to_alaw(s) : pcm16_to_ulaw(s);
    }
    memcpy(g_dl_history, x + PCM_FRAME_SAMPLES, sizeof(g_dl_history));
}

static void ul_ring_reset(void) {
    pthread_mutex_lock(&g_ul_lock);
    memset(&rx_rtp, 0, sizeof(rx_rtp));
    g_ul_r = g_ul_w = g_ul_cnt = 0;
    g_ul_primed = false;
    pthread_mutex_unlock(&g_ul_lock);
}

static void ul_ring_push(const int16_t *samples, size_t n) {
    if (!samples || n == 0) return;
    pthread_mutex_lock(&g_ul_lock);
    /* Prevent unbounded latency buildup: if > 140ms queued, drop oldest 20ms */
    while (g_ul_cnt + n > UL_MAX_QUEUE_SAMPLES && g_ul_cnt >= PCM_FRAME_SAMPLES) {
        g_ul_r = (g_ul_r + PCM_FRAME_SAMPLES) % UL_RING_CAP;
        g_ul_cnt -= PCM_FRAME_SAMPLES;
    }
    for (size_t i = 0; i < n; i++) {
        if (g_ul_cnt >= UL_RING_CAP) {
            g_ul_r = (g_ul_r + 1) % UL_RING_CAP;
            g_ul_cnt--;
        }
        g_ul_ring[g_ul_w] = samples[i];
        g_ul_w = (g_ul_w + 1) % UL_RING_CAP;
        g_ul_cnt++;
    }
    if (g_ul_cnt >= PCM_FRAME_SAMPLES * 2)
        g_ul_primed = true;
    pthread_mutex_unlock(&g_ul_lock);
}

static void ul_ring_pop_20ms(int16_t out[PCM_FRAME_SAMPLES]) {
    pthread_mutex_lock(&g_ul_lock);
    if (rtp_rx_pop_locked(out)) {
        /* Do not replay stale WebAudio samples when a SIP stream ends. */
        g_ul_r = g_ul_w = g_ul_cnt = 0;
        g_ul_primed = false;
        pthread_mutex_unlock(&g_ul_lock);
        return;
    }
    if (!g_ul_primed || g_ul_cnt < PCM_FRAME_SAMPLES) {
        if (g_ul_cnt == 0) g_ul_primed = false;
        memset(out, 0, PCM_FRAME_BYTES);
        pthread_mutex_unlock(&g_ul_lock);
        return;
    }
    for (size_t i = 0; i < PCM_FRAME_SAMPLES; i++) {
        out[i] = g_ul_ring[g_ul_r];
        g_ul_r = (g_ul_r + 1) % UL_RING_CAP;
    }
    g_ul_cnt -= PCM_FRAME_SAMPLES;
    if (g_ul_cnt == 0) g_ul_primed = false;
    pthread_mutex_unlock(&g_ul_lock);
}

static void rtp_send_dl_20ms(const int16_t pcm[PCM_FRAME_SAMPLES]) {
    pthread_mutex_lock(&g_lock);
    int rfd = g_rtp_fd;
    socklen_t alen = g_rtp_peer_alen;
    struct sockaddr_storage dst = g_rtp_peer_addr;
    int pt = g_rtp_pt;
    bool active = (g_sip_dlg == SIP_DLG_ACTIVE || g_sip_dlg == SIP_DLG_UAS_RINGING || g_sip_dlg == SIP_DLG_UAC_RINGING);
    bool can_send = active && rfd >= 0 && alen > 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    uint32_t ssrc = g_rtp_ssrc;
    bool marker = false;
    if (can_send) {
        seq = g_rtp_seq++;
        ts = g_rtp_ts;
        g_rtp_ts += RTP_PAYLOAD_20MS; /* Both G.722 (RFC 3551 §4.5.2) & G.711 advance RTP clock by 160 per 20ms */
        if (g_rtp_marker_next) {
            marker = true;
            g_rtp_marker_next = false;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (!can_send) return;

    if (marker) {
        g722_state_init(&g_g722_enc);
        memset(g_dl_history, 0, sizeof(g_dl_history));
    }

    uint8_t pkt[12 + RTP_PAYLOAD_20MS];
    pkt[0] = 0x80; /* RTP v2 */
    pkt[1] = (uint8_t)((pt & 0x7F) | (marker ? 0x80 : 0));
    pkt[2] = (uint8_t)(seq >> 8);
    pkt[3] = (uint8_t)(seq & 0xFF);
    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)(ts >> 16);
    pkt[6] = (uint8_t)(ts >> 8);
    pkt[7] = (uint8_t)(ts & 0xFF);
    pkt[8]  = (uint8_t)(ssrc >> 24);
    pkt[9]  = (uint8_t)(ssrc >> 16);
    pkt[10] = (uint8_t)(ssrc >> 8);
    pkt[11] = (uint8_t)(ssrc & 0xFF);

    if (pt == 9) {
        /* True 16 kHz Wideband HD Voice (ITU-T G.722 64 kbps: 320 samples -> 160 bytes) */
        g722_encode_64k(&g_g722_enc, pkt + 12, pcm, PCM_FRAME_SAMPLES);
    } else {
        g711_encode_20ms(pkt + 12, pcm, pt);
    }
    sendto(rfd, pkt, sizeof(pkt), MSG_DONTWAIT, (struct sockaddr *)&dst, alen);
}

static void ws_broadcast_pcm(const uint8_t *pcm_bytes, size_t len);

/* -------------------- AudioReach QAHW DSP Voice Bridge -------------------- */
static bool dsp_init_syms(void) {
    if (g_dsp.syms_ok) return true;
    g_dsp.dl = dlopen("libqahw.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_dsp.dl) g_dsp.dl = dlopen("/proc/1/root/usr/lib/libqahw.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_dsp.dl) {
        fprintf(stderr, "[u60-voiced] dlopen libqahw.so failed: %s\n", dlerror());
        return false;
    }
    g_dsp.load_module       = (qahw_load_module_fn)dlsym(g_dsp.dl, "qahw_load_module");
    g_dsp.unload_module     = (qahw_unload_module_fn)dlsym(g_dsp.dl, "qahw_unload_module");
    g_dsp.stream_open       = (qahw_stream_open_fn)dlsym(g_dsp.dl, "qahw_stream_open");
    g_dsp.stream_close      = (qahw_stream_close_fn)dlsym(g_dsp.dl, "qahw_stream_close");
    g_dsp.stream_start      = (qahw_stream_start_fn)dlsym(g_dsp.dl, "qahw_stream_start");
    g_dsp.stream_stop       = (qahw_stream_stop_fn)dlsym(g_dsp.dl, "qahw_stream_stop");
    g_dsp.stream_standby    = (qahw_stream_standby_fn)dlsym(g_dsp.dl, "qahw_stream_standby");
    g_dsp.stream_set_volume = (qahw_stream_set_volume_fn)dlsym(g_dsp.dl, "qahw_stream_set_volume");
    g_dsp.stream_set_mute   = (qahw_stream_set_mute_fn)dlsym(g_dsp.dl, "qahw_stream_set_mute");
    g_dsp.stream_read       = (qahw_stream_read_fn)dlsym(g_dsp.dl, "qahw_stream_read");
    g_dsp.stream_write      = (qahw_stream_write_fn)dlsym(g_dsp.dl, "qahw_stream_write");
    g_dsp.stream_get_buf_sz = (qahw_stream_get_buffer_size_fn)dlsym(g_dsp.dl, "qahw_stream_get_buffer_size");

    g_dsp.syms_ok = (g_dsp.load_module && g_dsp.unload_module && g_dsp.stream_open &&
                     g_dsp.stream_close && g_dsp.stream_start && g_dsp.stream_stop &&
                     g_dsp.stream_read && g_dsp.stream_write && g_dsp.stream_get_buf_sz);
    return g_dsp.syms_ok;
}

static void dsp_apply_volume_dsp_locked(int vol) {
    if (!g_dsp.voice_hdl || !g_dsp.stream_set_volume) return;
    struct qahw_channel_vol_abi vp = { .channel = 0, .vol = (float)vol / 100.0f };
    struct qahw_volume_data_abi vd = { .num_of_channels = 1, .vol_pair = &vp };
    g_dsp.stream_set_volume(g_dsp.voice_hdl, vd);
}

static void dsp_apply_mute_dsp_locked(bool muted) {
    if (!g_dsp.voice_hdl || !g_dsp.stream_set_mute) return;
    struct qahw_mute_data_abi md = { .enable = muted, .direction = QAHW_STREAM_INPUT };
    g_dsp.stream_set_mute(g_dsp.voice_hdl, md);
}

static void dsp_sync_volume(void) {
    pthread_mutex_lock(&g_dsp_lock);
    if (g_dsp.voice_hdl && g_dsp.stream_set_volume) {
        pthread_mutex_lock(&g_lock);
        int vol = g_cfg.volume;
        pthread_mutex_unlock(&g_lock);
        dsp_apply_volume_dsp_locked(vol);
    }
    pthread_mutex_unlock(&g_dsp_lock);
}

static void dsp_sync_mute(void) {
    pthread_mutex_lock(&g_dsp_lock);
    if (g_dsp.voice_hdl && g_dsp.stream_set_mute) {
        pthread_mutex_lock(&g_lock);
        bool muted = g_muted;
        pthread_mutex_unlock(&g_lock);
        dsp_apply_mute_dsp_locked(muted);
    }
    pthread_mutex_unlock(&g_dsp_lock);
}

static void capture_retry(qahw_stream_handle_t *in_hdl, unsigned errors) {
    if (errors == 4 && g_dsp.stream_standby)
        g_dsp.stream_standby(in_hdl);
    unsigned delay_ms = errors < 4 ? 20 : errors < 8 ? 40 : 160;
    /* Keep hangup responsive and resume quickly on the alerting -> active edge. */
    for (unsigned elapsed = 0; elapsed < delay_ms && g_dsp.running && !g_stop; elapsed += 20) {
        usleep(20000);
        pthread_mutex_lock(&g_lock);
        bool active = g_qmi_state == QMI_CALL_STATE_CONVERSATION;
        pthread_mutex_unlock(&g_lock);
        if (active) break;
    }
}

static void *dsp_rx_thread_fn(void *arg) {
    (void)arg;
    qahw_stream_handle_t *in_hdl = NULL;
    static const uint32_t rx_devs[2]  = { AUDIO_DEVICE_IN_BACK_MIC, 0x80000010u /* AUDIO_DEVICE_IN_WIRED_HEADSET */ };
    static const uint32_t rx_rates[3] = { PCM_RATE /* 16000 */, 48000, 8000 };
    static const uint32_t rx_masks[3] = { AUDIO_CHANNEL_IN_MONO, 0x1u, 0x0u };
    struct qahw_stream_attributes_abi attr;
    uint32_t rx_rate = PCM_RATE;
    uint32_t chosen_dev = rx_devs[0], chosen_mask = rx_masks[0];
    int rx_ch = 1;

    for (size_t ri = 0; ri < 3 && !in_hdl; ri++) {
        for (size_t di = 0; di < 2 && !in_hdl; di++) {
            for (size_t mi = 0; mi < 3 && !in_hdl; mi++) {
                uint32_t in_dev[1] = { rx_devs[di] };
                memset(&attr, 0, sizeof(attr));
                attr.type = QAHW_AUDIO_CAPTURE_VOICE_CALL_RX;
                attr.direction = QAHW_STREAM_INPUT;
                attr.sample_rate = rx_rates[ri];
                attr.channel_mask = rx_masks[mi];
                attr.format = AUDIO_FORMAT_PCM_16_BIT;
                if (g_dsp.stream_open(g_dsp.mod, attr, 1, in_dev, 0, NULL, NULL, NULL, &in_hdl) == 0 && in_hdl) {
                    rx_rate = rx_rates[ri];
                    chosen_dev = rx_devs[di];
                    chosen_mask = rx_masks[mi];
                } else {
                    in_hdl = NULL;
                }
            }
        }
    }
    if (!in_hdl) {
        fprintf(stderr, "[u60-voiced] QAHW RX capture open failed\n");
        return NULL;
    }
    g_dsp.rx_hw_rate = rx_rate;
    fprintf(stderr, "[u60-voiced] QAHW RX capture open ok (rate=%u, mask=0x%x, dev=0x%x)\n",
            rx_rate, chosen_mask, chosen_dev);

    size_t frame_bytes_hw = (rx_rate == 48000) ? (size_t)(960 * rx_ch * 2)
                          : ((rx_rate == 8000) ? (size_t)(160 * rx_ch * 2) : PCM_FRAME_BYTES);
    size_t in_sz = frame_bytes_hw, out_sz = 0;
    g_dsp.stream_get_buf_sz(in_hdl, &in_sz, &out_sz);
    if (in_sz < frame_bytes_hw || in_sz > 16384) in_sz = frame_bytes_hw;

    uint8_t *buf = calloc(1, in_sz);
    if (!buf) {
        g_dsp.stream_close(in_hdl);
        return NULL;
    }

    uint8_t rx16k_frame[PCM_FRAME_BYTES];
    size_t rx16k_pos = 0;
    int16_t ds_frame[PCM_FRAME_SAMPLES];
    int ds_pos = 0;
    int16_t triad[3] = {0, 0, 0};
    int cnt3 = 0;
    int16_t prev48_s = 0;
    int16_t prev8_s = 0;
    unsigned read_errors = 0;

    while (g_dsp.running && !g_stop) {
        qahw_buffer_abi_t qb;
        memset(&qb, 0, sizeof(qb));
        qb.buffer = buf;
        qb.size = in_sz;
        ssize_t nr = g_dsp.stream_read(in_hdl, &qb);
        if (nr <= 0) {
            /* PAL can fail continuously while the call is alerting. Do not
             * join a partial frame across a gap or retry every 10 ms forever.
             * Standby affects only this thread's capture stream. */
            rx16k_pos = ds_pos = cnt3 = 0;
            prev48_s = prev8_s = 0;
            if (g_dsp.running && !g_stop)
                capture_retry(in_hdl, ++read_errors);
            continue;
        }
        read_errors = 0;
        size_t valid = ((size_t)nr <= in_sz) ? (size_t)nr : in_sz;
        valid &= ~(size_t)1; /* keep 16-bit sample alignment */
        if (rx_rate == PCM_RATE) {
            size_t off = 0;
            while (off < valid) {
                size_t need = PCM_FRAME_BYTES - rx16k_pos;
                size_t take = (valid - off < need) ? (valid - off) : need;
                if (rx16k_pos == 0 && take == PCM_FRAME_BYTES) {
                    vm_write_rx_pcm_20ms(buf + off, PCM_FRAME_BYTES);
                    rtp_send_dl_20ms((const int16_t *)(buf + off));
                    ws_broadcast_pcm(buf + off, PCM_FRAME_BYTES);
                } else {
                    memcpy(rx16k_frame + rx16k_pos, buf + off, take);
                    rx16k_pos += take;
                    if (rx16k_pos == PCM_FRAME_BYTES) {
                        vm_write_rx_pcm_20ms(rx16k_frame, PCM_FRAME_BYTES);
                        rtp_send_dl_20ms((const int16_t *)rx16k_frame);
                        ws_broadcast_pcm(rx16k_frame, PCM_FRAME_BYTES);
                        rx16k_pos = 0;
                    }
                }
                off += take;
            }
        } else if (rx_rate == 48000) {
            /* 48000 Hz -> 16000 Hz 3:1 anti-aliased decimation ([1, 2, 2, 1]/6 FIR low-pass) */
            const int16_t *s16 = (const int16_t *)buf;
            size_t nsamp = valid / sizeof(int16_t);
            for (size_t i = 0; i < nsamp; i++) {
                triad[cnt3++] = s16[i];
                if (cnt3 == 3) {
                    int32_t filt = ((int32_t)prev48_s + 2 * (int32_t)triad[0] +
                                    2 * (int32_t)triad[1] + (int32_t)triad[2]) / 6;
                    prev48_s = triad[2];
                    cnt3 = 0;
                    ds_frame[ds_pos++] = g722_clip_i16(filt);
                    if (ds_pos == PCM_FRAME_SAMPLES) {
                        vm_write_rx_pcm_20ms((const uint8_t *)ds_frame, PCM_FRAME_BYTES);
                        rtp_send_dl_20ms(ds_frame);
                        ws_broadcast_pcm((const uint8_t *)ds_frame, PCM_FRAME_BYTES);
                        ds_pos = 0;
                    }
                }
            }
        } else {
            /* 8000 Hz -> 16000 Hz 1:2 linear interpolation fallback */
            const int16_t *s16 = (const int16_t *)buf;
            size_t nsamp = valid / sizeof(int16_t);
            for (size_t i = 0; i < nsamp; i++) {
                int16_t cur = s16[i];
                ds_frame[ds_pos++] = (int16_t)(((int32_t)prev8_s + (int32_t)cur) >> 1);
                ds_frame[ds_pos++] = cur;
                prev8_s = cur;
                if (ds_pos >= PCM_FRAME_SAMPLES) {
                    vm_write_rx_pcm_20ms((const uint8_t *)ds_frame, PCM_FRAME_BYTES);
                    rtp_send_dl_20ms(ds_frame);
                    ws_broadcast_pcm((const uint8_t *)ds_frame, PCM_FRAME_BYTES);
                    ds_pos = 0;
                }
            }
        }
    }

    free(buf);
    if (g_dsp.stream_standby) g_dsp.stream_standby(in_hdl);
    g_dsp.stream_close(in_hdl);
    return NULL;
}

static void *dsp_tx_thread_fn(void *arg) {
    (void)arg;
    qahw_stream_handle_t *out_hdl = NULL;
    uint32_t out_dev[1] = { AUDIO_DEVICE_OUT_SPEAKER };
    struct qahw_stream_attributes_abi attr;
    uint32_t tx_rate = PCM_RATE;
    int tx_ch = 1;

    memset(&attr, 0, sizeof(attr));
    attr.type = QAHW_AUDIO_PLAYBACK_VOICE_CALL_MUSIC;
    attr.direction = QAHW_STREAM_OUTPUT;
    attr.sample_rate = PCM_RATE; /* 16000 Hz */
    attr.channel_mask = AUDIO_CHANNEL_OUT_MONO;
    attr.format = AUDIO_FORMAT_PCM_16_BIT;

    if (g_dsp.stream_open(g_dsp.mod, attr, 1, out_dev, 0, NULL, NULL, NULL, &out_hdl) != 0 || !out_hdl) {
        /* Fallback to 48kHz stereo (exact qahw_voice_test.c in_call_playback config) */
        out_hdl = NULL;
        memset(&attr, 0, sizeof(attr));
        attr.type = QAHW_AUDIO_PLAYBACK_VOICE_CALL_MUSIC;
        attr.direction = QAHW_STREAM_OUTPUT;
        attr.sample_rate = 48000;
        attr.channel_mask = AUDIO_CHANNEL_OUT_STEREO;
        attr.format = AUDIO_FORMAT_PCM_16_BIT;
        if (g_dsp.stream_open(g_dsp.mod, attr, 1, out_dev, 0, NULL, NULL, NULL, &out_hdl) == 0 && out_hdl) {
            tx_rate = 48000;
            tx_ch = 2;
        } else {
            out_hdl = NULL;
            memset(&attr, 0, sizeof(attr));
            attr.type = QAHW_AUDIO_PLAYBACK_VOICE_CALL_MUSIC;
            attr.direction = QAHW_STREAM_OUTPUT;
            attr.sample_rate = 8000;
            attr.channel_mask = AUDIO_CHANNEL_OUT_MONO;
            attr.format = AUDIO_FORMAT_PCM_16_BIT;
            if (g_dsp.stream_open(g_dsp.mod, attr, 1, out_dev, 0, NULL, NULL, NULL, &out_hdl) == 0 && out_hdl) {
                tx_rate = 8000;
                tx_ch = 1;
            } else {
                fprintf(stderr, "[u60-voiced] QAHW TX playback open failed\n");
                return NULL;
            }
        }
    }
    g_dsp.tx_hw_rate = tx_rate;
    fprintf(stderr, "[u60-voiced] QAHW TX playback open ok (rate=%u, ch=%d)\n", tx_rate, tx_ch);

    int16_t frame[PCM_FRAME_SAMPLES];
    int16_t up48_st[960 * 2];
    int16_t dn8_m[160];
    int16_t prev_s = 0;
    uint64_t next_tick = mono_ms();

    while (g_dsp.running && !g_stop) {
        int vmp = g_vm_phase;
        if (vmp == VM_PHASE_GREETING) {
            if (!vm_fill_greeting_20ms(frame)) {
                g_vm_phase_ms = mono_ms();
                g_vm_phase = VM_PHASE_RECORDING;
                pthread_mutex_lock(&g_lock);
                publish_state_locked(true);
                pthread_mutex_unlock(&g_lock);
            }
        } else if (vmp == VM_PHASE_RECORDING || vmp == VM_PHASE_ANSWERING) {
            /* Silent TX during voicemail recording so caller hears zero echo */
            memset(frame, 0, sizeof(frame));
        } else {
            ul_ring_pop_20ms(frame);
            if (g_muted) memset(frame, 0, sizeof(frame));
        }

        qahw_buffer_abi_t qb;
        memset(&qb, 0, sizeof(qb));
        if (tx_rate == PCM_RATE && tx_ch == 1) {
            qb.buffer = frame;
            qb.size = PCM_FRAME_BYTES;
        } else if (tx_rate == 48000) {
            /* Linear 1:3 upsampler (16kHz mono -> 48kHz stereo: 320 -> 960 stereo frames) */
            int o = 0;
            for (int i = 0; i < PCM_FRAME_SAMPLES; i++) {
                int32_t s_cur = frame[i];
                for (int k = 1; k <= 3; k++) {
                    int16_t interp = (int16_t)(((int32_t)prev_s * (3 - k) + s_cur * k) / 3);
                    up48_st[o++] = interp;
                    up48_st[o++] = interp;
                }
                prev_s = (int16_t)s_cur;
            }
            qb.buffer = up48_st;
            qb.size = sizeof(up48_st);
        } else {
            /* 2:1 decimation fallback (16kHz mono -> 8kHz mono) */
            for (int i = 0; i < 160; i++) {
                int32_t s0 = frame[2 * i], s1 = frame[2 * i + 1];
                dn8_m[i] = g722_clip_i16(((int32_t)prev_s + (s0 << 1) + s1) >> 2);
                prev_s = (int16_t)s1;
            }
            qb.buffer = dn8_m;
            qb.size = sizeof(dn8_m);
        }
        ssize_t nw = g_dsp.stream_write(out_hdl, &qb);

        next_tick += 20;
        uint64_t now = mono_ms();
        if (nw <= 0) {
            usleep(20000);
            next_tick = mono_ms();
        } else if (now + 2 < next_tick) {
            /* If HAL write returned immediately without blocking for 20ms, pace at 20ms */
            usleep((useconds_t)((next_tick - now) * 1000ULL));
        } else if (now > next_tick + 60) {
            next_tick = now;
        }
    }

    if (g_dsp.stream_standby) g_dsp.stream_standby(out_hdl);
    g_dsp.stream_close(out_hdl);
    return NULL;
}

static void dsp_start_session(void) {
    pthread_mutex_lock(&g_dsp_lock);
    if (g_dsp.running) {
        pthread_mutex_unlock(&g_dsp_lock);
        return;
    }
    if (!dsp_init_syms()) {
        pthread_mutex_unlock(&g_dsp_lock);
        return;
    }

    /* Load audio.primary once per daemon lifetime — never call qahw_unload_module
     * (libpal.so C++ global teardown crashes if unloaded & reloaded in-process). */
    if (!g_dsp.mod) {
        g_dsp.mod = g_dsp.load_module("audio.primary");
        if (!g_dsp.mod) {
            fprintf(stderr, "[u60-voiced] qahw_load_module(audio.primary) failed\n");
            pthread_mutex_unlock(&g_dsp_lock);
            return;
        }
    }

    struct qahw_stream_attributes_abi vattr;
    memset(&vattr, 0, sizeof(vattr));
    vattr.type = QAHW_VOICE_CALL;
    vattr.direction = QAHW_STREAM_INPUT_OUTPUT;
    vattr.vsid = "11C05000";
    uint32_t out_dev[1] = { AUDIO_DEVICE_OUT_SPEAKER };

    g_dsp.voice_hdl = NULL;
    if (g_dsp.stream_open(g_dsp.mod, vattr, 1, out_dev, 0, NULL, NULL, NULL, &g_dsp.voice_hdl) != 0 || !g_dsp.voice_hdl) {
        fprintf(stderr, "[u60-voiced] qahw_stream_open(QAHW_VOICE_CALL) failed\n");
        pthread_mutex_unlock(&g_dsp_lock);
        return;
    }

    if (g_dsp.stream_start(g_dsp.voice_hdl) != 0) {
        fprintf(stderr, "[u60-voiced] qahw_stream_start(QAHW_VOICE_CALL) failed\n");
        g_dsp.stream_close(g_dsp.voice_hdl);
        g_dsp.voice_hdl = NULL;
        pthread_mutex_unlock(&g_dsp_lock);
        return;
    }

    pthread_mutex_lock(&g_lock);
    int vol = g_cfg.volume;
    bool muted = g_muted;
    g_rtp_marker_next = true;
    rtp_rx_reset();
    pthread_mutex_unlock(&g_lock);

    dsp_apply_volume_dsp_locked(vol);
    dsp_apply_mute_dsp_locked(muted);
    ul_ring_reset();

    g_dsp.running = true;
    g_dsp.rx_joined = (pthread_create(&g_dsp.rx_tid, NULL, dsp_rx_thread_fn, NULL) != 0);
    g_dsp.tx_joined = (pthread_create(&g_dsp.tx_tid, NULL, dsp_tx_thread_fn, NULL) != 0);
    pthread_mutex_unlock(&g_dsp_lock);
    fprintf(stderr, "[u60-voiced] AudioReach DSP voice session + RX/TX PCM bridge ACTIVE\n");
}

static void dsp_stop_session(void) {
    pthread_mutex_lock(&g_dsp_lock);
    if (!g_dsp.running && !g_dsp.voice_hdl) {
        pthread_mutex_unlock(&g_dsp_lock);
        return;
    }
    g_dsp.running = false;
    if (!g_dsp.rx_joined) { pthread_join(g_dsp.rx_tid, NULL); g_dsp.rx_joined = true; }
    if (!g_dsp.tx_joined) { pthread_join(g_dsp.tx_tid, NULL); g_dsp.tx_joined = true; }
    if (g_dsp.voice_hdl) {
        g_dsp.stream_stop(g_dsp.voice_hdl);
        usleep(80000);
        g_dsp.stream_close(g_dsp.voice_hdl);
        g_dsp.voice_hdl = NULL;
    }
    ul_ring_reset();
    pthread_mutex_unlock(&g_dsp_lock);
    fprintf(stderr, "[u60-voiced] AudioReach DSP voice session CLOSED\n");
}

/* -------------------- Raw AF_QIPCRTR QMI Voice & IMSA Engine -------------------- */
static int qrtr_open_service(uint32_t svc_id, uint32_t *out_node, uint32_t *out_port) {
    int sock = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) return -1;

    struct sockaddr_qrtr sq;
    socklen_t sl = sizeof(sq);
    if (getsockname(sock, (struct sockaddr *)&sq, &sl) < 0) {
        close(sock);
        return -1;
    }

    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = svc_id;
    struct sockaddr_qrtr ctrl = { .sq_family = AF_QIPCRTR, .sq_node = sq.sq_node, .sq_port = QRTR_PORT_CTRL };
    if (sendto(sock, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(sock);
        return -1;
    }

    bool found = false;
    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    while (poll(&pfd, 1, 800) > 0) {
        struct qrtr_ctrl_pkt rsp;
        struct sockaddr_qrtr from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &fl);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (rsp.cmd == QRTR_TYPE_NEW_SERVER) {
            if (!rsp.server.service && !rsp.server.node && !rsp.server.port) break;
            if (rsp.server.service == svc_id && !found) {
                *out_node = rsp.server.node;
                *out_port = rsp.server.port;
                found = true;
            }
        }
    }
    if (!found) {
        close(sock);
        return -1;
    }
    return sock;
}

static int qmi_send_async(int sock, uint32_t node, uint32_t port, uint16_t txn, uint16_t msg_id,
                          const uint8_t *tlvs, uint16_t tlv_len) {
    if (sock < 0 || 7 + (size_t)tlv_len > 512) return -1;
    uint8_t buf[512];
    buf[0] = 0x00;
    buf[1] = (uint8_t)(txn & 0xFF);
    buf[2] = (uint8_t)(txn >> 8);
    buf[3] = (uint8_t)(msg_id & 0xFF);
    buf[4] = (uint8_t)(msg_id >> 8);
    buf[5] = (uint8_t)(tlv_len & 0xFF);
    buf[6] = (uint8_t)(tlv_len >> 8);
    if (tlv_len && tlvs) memcpy(buf + 7, tlvs, tlv_len);
    struct sockaddr_qrtr dst = { .sq_family = AF_QIPCRTR, .sq_node = node, .sq_port = port };
    return (sendto(sock, buf, 7 + tlv_len, 0, (struct sockaddr *)&dst, sizeof(dst)) >= 0) ? 0 : -1;
}

static const char *qmi_mode_to_rat(uint8_t call_type, uint8_t mode) {
    /* call_mode_enum_v02: 0x01=CDMA, 0x02=GSM, 0x03=UMTS, 0x04=LTE, 0x05=TDS, 0x07=WLAN, 0x09=NR5G */
    if (mode == 0x09) return "5G VoNR";
    if (mode == 0x07) return "VoWiFi";
    if (mode == 0x04 && call_type == 0x02 /* CALL_TYPE_VOICE_IP_V02 */) return "VoLTE";
    if (mode == 0x01 || mode == 0x02 || mode == 0x03 || mode == 0x05 ||
        (mode == 0x04 && call_type != 0x02)) return "CS";
    if (call_type == 0x02) return ims_voice_access();
    return g_ims_voice_full ? ims_voice_access() : "Voice";
}

static const char *qmi_state_to_str(uint8_t st) {
    switch (st) {
    case QMI_CALL_STATE_ORIGINATION:
    case QMI_CALL_STATE_CC_IN_PROGRESS: return "dialing";
    case QMI_CALL_STATE_ALERTING:       return "alerting";
    case QMI_CALL_STATE_INCOMING:
    case QMI_CALL_STATE_SETUP:
    case QMI_CALL_STATE_WAITING:        return "incoming";
    case QMI_CALL_STATE_CONVERSATION:   return "active";
    case QMI_CALL_STATE_HOLD:           return "holding";
    case QMI_CALL_STATE_DISCONNECTING:  return "ending";
    default:                            return "idle";
    }
}

static bool modem_answer_locked(char *err, size_t err_sz);
static bool modem_hangup_locked(char *err, size_t err_sz);

static bool vm_start_auto_answer_locked(char *err, size_t err_sz) {
    if (!g_qcci.voice_clnt || g_call_id == 0 ||
        (g_qmi_state != QMI_CALL_STATE_INCOMING && g_qmi_state != QMI_CALL_STATE_WAITING && g_qmi_state != QMI_CALL_STATE_SETUP)) {
        if (err && err_sz) snprintf(err, err_sz, "当前没有正在振铃的来电");
        return false;
    }
    if (g_vm_phase != VM_PHASE_NONE)
        return true;

    /* Cancel any ringing SIP UAC softphone leg before answering into voicemail */
    if (g_sip_dlg == SIP_DLG_UAC_RINGING)
        sip_on_modem_state_change_locked(g_qmi_state, QMI_CALL_STATE_END);

    g_vm_phase = VM_PHASE_ANSWERING;
    g_vm_phase_ms = mono_ms();
    char aerr[64] = "";
    if (!modem_answer_locked(aerr, sizeof(aerr))) {
        g_vm_phase = VM_PHASE_NONE;
        if (err && err_sz) snprintf(err, err_sz, "%s", aerr);
        return false;
    }
    publish_state_locked(true);
    return true;
}

static bool qcci_init_syms(void) {
    if (g_qcci.syms_ok) return true;
    g_qcci.dl_enc = dlopen("libqmi_encdec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_qcci.dl_enc) g_qcci.dl_enc = dlopen("/proc/1/root/usr/lib/libqmi_encdec.so", RTLD_NOW | RTLD_GLOBAL);

    g_qcci.dl_cci = dlopen("libqmi_cci.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_qcci.dl_cci) g_qcci.dl_cci = dlopen("/proc/1/root/usr/lib/libqmi_cci.so", RTLD_NOW | RTLD_GLOBAL);

    g_qcci.dl_svc = dlopen("libqmiservices.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_qcci.dl_svc) g_qcci.dl_svc = dlopen("/proc/1/root/usr/lib/libqmiservices.so", RTLD_NOW | RTLD_GLOBAL);

    if (!g_qcci.dl_cci || !g_qcci.dl_svc) {
        fprintf(stderr, "[u60-voiced] dlopen libqmi_cci/libqmiservices failed: %s\n", dlerror());
        return false;
    }

    g_qcci.get_voice_obj  = (voice_get_service_obj_fn)dlsym(g_qcci.dl_svc, "voice_get_service_object_internal_v02");
    g_qcci.get_struct_len = (qmi_idl_get_c_struct_len_fn)dlsym(RTLD_DEFAULT, "qmi_idl_get_message_c_struct_len");
    if (!g_qcci.get_struct_len && g_qcci.dl_enc)
        g_qcci.get_struct_len = (qmi_idl_get_c_struct_len_fn)dlsym(g_qcci.dl_enc, "qmi_idl_get_message_c_struct_len");
    g_qcci.init_instance  = (qmi_client_init_instance_fn)dlsym(g_qcci.dl_cci, "qmi_client_init_instance");
    g_qcci.send_msg_sync  = (qmi_client_send_msg_sync_fn)dlsym(g_qcci.dl_cci, "qmi_client_send_msg_sync");
    g_qcci.send_raw_sync  = (qmi_client_send_raw_msg_sync_fn)dlsym(g_qcci.dl_cci, "qmi_client_send_raw_msg_sync");
    g_qcci.release        = (qmi_client_release_fn)dlsym(g_qcci.dl_cci, "qmi_client_release");

    if (g_qcci.ind_pipe[0] < 0) {
        if (pipe(g_qcci.ind_pipe) == 0) {
            for (int i = 0; i < 2; i++) {
                int fl = fcntl(g_qcci.ind_pipe[i], F_GETFL, 0);
                if (fl >= 0) fcntl(g_qcci.ind_pipe[i], F_SETFL, fl | O_NONBLOCK);
                int fdfl = fcntl(g_qcci.ind_pipe[i], F_GETFD, 0);
                if (fdfl >= 0) fcntl(g_qcci.ind_pipe[i], F_SETFD, fdfl | FD_CLOEXEC);
            }
        }
    }

    g_qcci.syms_ok = (g_qcci.get_voice_obj && g_qcci.init_instance &&
                      g_qcci.send_msg_sync && g_qcci.send_raw_sync && g_qcci.release);
    if (!g_qcci.syms_ok)
        fprintf(stderr, "[u60-voiced] QCCI symbol lookup incomplete\n");
    return g_qcci.syms_ok;
}

static uint32_t qcci_voice_msg_len(uint32_t msg_type, uint16_t msg_id, uint32_t fallback_len) {
    uint32_t out = 0;
    if (g_qcci.voice_svc_obj && g_qcci.get_struct_len &&
        g_qcci.get_struct_len(g_qcci.voice_svc_obj, msg_type, msg_id, &out) == 0 && out > 0)
        return out;
    return fallback_len;
}

static int qcci_voice_send_struct(uint16_t msg_id, void *req, uint32_t req_len,
                                  void *resp, uint32_t resp_len, unsigned int timeout_ms,
                                  uint16_t *out_qerr) {
    if (out_qerr) *out_qerr = 0;
    if (!g_qcci.voice_clnt || !g_qcci.send_msg_sync) return -1;
    int rc = g_qcci.send_msg_sync(g_qcci.voice_clnt, msg_id, req, req_len, resp, resp_len, timeout_ms);
    if (rc != 0) {
        if (out_qerr) *out_qerr = (uint16_t)(rc & 0xFFFF);
        return rc;
    }
    /* Decoded qmi_response_type_v01 at +0x00: { int32_t result; int32_t error; } (8 bytes) */
    if (resp && resp_len >= 8) {
        uint32_t res = 0, err = 0;
        memcpy(&res, (const uint8_t *)resp + 0, 4);
        memcpy(&err, (const uint8_t *)resp + 4, 4);
        if (res != 0) {
            if (out_qerr) *out_qerr = (uint16_t)(err ? (err & 0xFFFF) : 0xFF);
            return -2;
        }
    }
    return 0;
}

static int qcci_voice_send_raw(uint16_t msg_id, const uint8_t *req_tlv, uint32_t req_len,
                               uint8_t *resp_tlv, uint32_t resp_cap, uint32_t *out_resp_len,
                               unsigned int timeout_ms) {
    if (out_resp_len) *out_resp_len = 0;
    if (!g_qcci.voice_clnt || !g_qcci.send_raw_sync) return -1;
    uint8_t dummy[256];
    void *rbuf = resp_tlv ? (void *)resp_tlv : (void *)dummy;
    unsigned int rcap = resp_tlv ? resp_cap : (unsigned int)sizeof(dummy);
    unsigned int rlen = 0;
    int rc = g_qcci.send_raw_sync(g_qcci.voice_clnt, msg_id,
                                  (void *)req_tlv, req_len,
                                  rbuf, rcap, &rlen, timeout_ms);
    if (rc == 0 && out_resp_len)
        *out_resp_len = rlen;
    return rc;
}

/* Invoked on libqmi_cci internal reader thread: NEVER acquire g_lock or call send_msg_sync here!
 * Enqueue raw indication TLVs and wake main() poll() via ind_pipe. */
static void qcci_voice_ind_cb(void *user_handle, unsigned int msg_id,
                              void *ind_buf, unsigned int ind_buf_len, void *ind_cb_data) {
    (void)user_handle;
    (void)ind_cb_data;
    if (msg_id != QMI_VOICE_ALL_CALL_STATUS_IND)
        return;

    /* Immediately pin AP awake on QMI_VOICE indication before pm_autosleep can re-freeze userspace */
    voice_acquire_wakelock_now();

    pthread_mutex_lock(&g_qcci.ind_lock);
    if (g_qcci.ind_cnt >= QCCI_IND_Q_CAP) {
        g_qcci.ind_r = (g_qcci.ind_r + 1) % QCCI_IND_Q_CAP;
        g_qcci.ind_cnt--;
    }
    QcciIndItem *it = &g_qcci.ind_q[g_qcci.ind_w];
    it->msg_id = (uint16_t)msg_id;
    uint16_t cp = (ind_buf && ind_buf_len > 0)
                  ? (uint16_t)(ind_buf_len < sizeof(it->buf) ? ind_buf_len : sizeof(it->buf))
                  : 0;
    it->len = cp;
    if (cp > 0)
        memcpy(it->buf, ind_buf, cp);
    g_qcci.ind_w = (g_qcci.ind_w + 1) % QCCI_IND_Q_CAP;
    g_qcci.ind_cnt++;
    pthread_mutex_unlock(&g_qcci.ind_lock);

    if (g_qcci.ind_pipe[1] >= 0) {
        char wake = 'I';
        if (write(g_qcci.ind_pipe[1], &wake, 1) < 0) {}
    }
}

static void handle_call_table_update_locked(uint8_t cid, uint8_t st, uint8_t ctype, uint8_t dir, uint8_t mode, const char *num) {
    uint8_t prev_st = g_qmi_state;
    bool was_active_call = (prev_st != 0 && prev_st != QMI_CALL_STATE_END);

    if (cid == 0 || st == 0 || st == QMI_CALL_STATE_END) {
        int vm_dur = 0;
        bool was_vm = (g_vm_phase != VM_PHASE_NONE);
        if (was_vm)
            vm_dur = vm_close_and_commit_locked(g_call_rat);

        if (was_active_call) {
            time_t now = time(NULL);
            int dur = was_vm ? vm_dur :
                      ((g_call_ever_answered && g_call_ans_ts > 0 && now >= g_call_ans_ts)
                       ? (int)(now - g_call_ans_ts) : 0);
            bool missed = was_vm ? (vm_dur == 0) :
                          (strcmp(g_call_dir, "in") == 0 && !g_call_ever_answered && !g_call_local_ended);
            append_history_ext_locked(g_call_dir, g_remote_num, dur, missed, (was_vm && vm_dur > 0), g_call_rat);
            if (missed && g_cfg.bark_missed && !(was_vm && vm_dur > 0))
                trigger_bark_call("missed", g_hist[0].number, 0, g_hist[0].time);
        }
        g_call_id = 0;
        g_qmi_state = 0;
        g_setup_answered_cid = 0;
        g_dial_voip_pending = false;
        snprintf(g_call_state, sizeof(g_call_state), "idle");
        g_call_dir[0] = '\0';
        g_remote_num[0] = '\0';
        g_call_rat[0] = '\0';
        g_call_ring_ts = 0;
        g_call_ans_ts = 0;
        g_call_ever_answered = false;
        g_call_local_ended = false;
        g_bark_incoming_sent = false;
        g_muted = false;
        sip_on_modem_state_change_locked(prev_st, QMI_CALL_STATE_END);
        publish_state_locked(true);

        /* Tear down DSP outside g_lock to avoid blocking RX/TX threads acquiring g_lock */
        pthread_mutex_unlock(&g_lock);
        dsp_stop_session();
        pthread_mutex_lock(&g_lock);
        return;
    }

    g_call_id = cid;
    g_qmi_state = st;
    g_dial_voip_pending = false;
    g_last_error[0] = '\0';
    snprintf(g_call_state, sizeof(g_call_state), "%s", qmi_state_to_str(st));
    if (dir == 0x01) snprintf(g_call_dir, sizeof(g_call_dir), "out");
    else if (dir == 0x02) snprintf(g_call_dir, sizeof(g_call_dir), "in");
    else if (g_call_dir[0] == '\0') snprintf(g_call_dir, sizeof(g_call_dir), "out");

    if (num && num[0] != '\0')
        snprintf(g_remote_num, sizeof(g_remote_num), "%s", num);
    snprintf(g_call_rat, sizeof(g_call_rat), "%s", qmi_mode_to_rat(ctype, mode));

    if (!was_active_call) {
        g_call_ring_ts = time(NULL);
        g_call_ever_answered = false;
        g_call_local_ended = false;
        g_bark_incoming_sent = false;
    }

    /* Acknowledge QMI_CALL_STATE_SETUP (0x0A) via QMI_VOICE_SETUP_ANSWER (0x005C) if emitted */
    if (st == QMI_CALL_STATE_SETUP && g_setup_answered_cid != cid && g_qcci.voice_clnt) {
        uint8_t sa_accept[4] = { 0x01, 0x01, 0x00, cid };
        qcci_voice_send_raw(QMI_VOICE_SETUP_ANSWER, sa_accept, sizeof(sa_accept), NULL, 0, NULL, 500);
        g_setup_answered_cid = cid;
    }

    bool should_wake_lcd = false;
    if ((st == QMI_CALL_STATE_INCOMING || st == QMI_CALL_STATE_SETUP || st == QMI_CALL_STATE_WAITING) &&
        !g_bark_incoming_sent && !(g_cfg.vm_enabled && g_cfg.vm_ring_sec == 0)) {
        should_wake_lcd = true;
        if (g_remote_num[0] != '\0') {
            g_bark_incoming_sent = true;
            if (g_cfg.bark_incoming)
                trigger_bark_call("incoming", g_remote_num, 0, NULL);
        }
    }

    /* Immediate DND Voicemail mode (vm_ring_sec == 0) once MT enters INCOMING */
    if (st == QMI_CALL_STATE_INCOMING && strcmp(g_call_dir, "in") == 0 &&
        g_cfg.vm_enabled && g_cfg.vm_ring_sec == 0 && g_vm_phase == VM_PHASE_NONE) {
        vm_start_auto_answer_locked(NULL, 0);
    }

    if (st == QMI_CALL_STATE_CONVERSATION && !g_call_ever_answered) {
        g_call_ever_answered = true;
        g_call_ans_ts = time(NULL);
        if (g_vm_phase == VM_PHASE_ANSWERING) {
            vm_open_recording_file(g_remote_num);
            g_vm_phase = VM_PHASE_GREETING;
            g_vm_phase_ms = mono_ms();
        }
    }

    if (g_vm_phase == VM_PHASE_NONE)
        sip_on_modem_state_change_locked(prev_st, st);
    publish_state_locked(true);

    if (should_wake_lcd) {
        /* Publish /tmp/u60-voice-state.json FIRST, then wake LCD screen UI so incoming modal is ready on frame 1 */
        FILE *wf = fopen("/tmp/u60-wake-call", "w");
        if (wf) { fprintf(wf, "%u\n", (unsigned)cid); fclose(wf); }
        wake_screen_ui_proc();
    }

    /* Start AudioReach DSP session as soon as call enters ALERTING (ringback early media) or CONVERSATION */
    if ((st == QMI_CALL_STATE_ALERTING || st == QMI_CALL_STATE_CONVERSATION) && !g_dsp.running && g_hal_ready) {
        pthread_mutex_unlock(&g_lock);
        dsp_start_session();
        pthread_mutex_lock(&g_lock);
    }
}

static void parse_qmi_voice_calls_locked(uint16_t msg_id, const uint8_t *tlvs, size_t tlv_len) {
    uint8_t info_tlv_id = (msg_id == QMI_VOICE_ALL_CALL_STATUS_IND) ? 0x01 : 0x10;
    uint8_t num_tlv_id  = (msg_id == QMI_VOICE_ALL_CALL_STATUS_IND) ? 0x10 : 0x11;

    uint8_t best_id = 0, best_st = 0, best_type = 0, best_dir = 0, best_mode = 0;
    char numbers[16][40];
    memset(numbers, 0, sizeof(numbers));

    size_t pos = 0;
    while (pos + 3 <= tlv_len) {
        uint8_t t = tlvs[pos];
        uint16_t l = (uint16_t)tlvs[pos + 1] | ((uint16_t)tlvs[pos + 2] << 8);
        const uint8_t *v = tlvs + pos + 3;
        if (pos + 3 + l > tlv_len) break;

        if (t == num_tlv_id && l >= 1) {
            uint8_t cnt = v[0];
            size_t o = 1;
            /* In 0x002F (GET_ALL_CALL_INFO), remote_party_number2 has 4 header bytes {cid, dir, pi, len};
             * in 0x002E (ALL_CALL_STATUS_IND), remote_party_number has 3 header bytes {cid, pi, len}. */
            size_t hdr_sz = (msg_id == QMI_VOICE_GET_ALL_CALL_INFO && cnt == 1 && l >= 5 && (size_t)(1 + 4 + v[4]) == l) ? 4 : 3;
            for (uint8_t i = 0; i < cnt && o + hdr_sz <= l; i++) {
                uint8_t cid = v[o];
                uint8_t slen = v[o + hdr_sz - 1];
                o += hdr_sz;
                if (o + slen > l) break;
                if (cid < 16 && slen > 0) {
                    size_t cp = slen < 39 ? slen : 39;
                    memcpy(numbers[cid], v + o, cp);
                    numbers[cid][cp] = '\0';
                }
                o += slen;
            }
        }
        pos += 3 + l;
    }

    pos = 0;
    bool saw_call_list = false;
    uint16_t end_reason = 0, sip_err = 0;
    while (pos + 3 <= tlv_len) {
        uint8_t t = tlvs[pos];
        uint16_t l = (uint16_t)tlvs[pos + 1] | ((uint16_t)tlvs[pos + 2] << 8);
        const uint8_t *v = tlvs + pos + 3;
        if (pos + 3 + l > tlv_len) break;

        if (t == info_tlv_id && l >= 1) {
            saw_call_list = true;
            uint8_t cnt = v[0];
            size_t o = 1;
            for (uint8_t i = 0; i < cnt && o + 7 <= l; i++, o += 7) {
                uint8_t cid = v[o + 0];
                uint8_t st  = v[o + 1];
                uint8_t tp  = v[o + 2];
                uint8_t dr  = v[o + 3];
                uint8_t md  = v[o + 4];
                if (st != QMI_CALL_STATE_END &&
                    (best_id == 0 || st == QMI_CALL_STATE_CONVERSATION || st == QMI_CALL_STATE_INCOMING || st == QMI_CALL_STATE_SETUP)) {
                    best_id = cid; best_st = st; best_type = tp; best_dir = dr; best_mode = md;
                } else if (best_id == 0) {
                    best_id = cid; best_st = st; best_type = tp; best_dir = dr; best_mode = md;
                }
            }
        } else if (msg_id == QMI_VOICE_ALL_CALL_STATUS_IND && t == 0x15 && l >= 4) {
            /* TLV 0x15: call_end_reason list { cnt(1B), call_id(1B), call_end_reason(2B LE) } */
            end_reason = (uint16_t)v[2] | ((uint16_t)v[3] << 8);
        } else if (msg_id == QMI_VOICE_ALL_CALL_STATUS_IND && (t == 0x22 || t == 0x2B) && l >= 4) {
            sip_err = (uint16_t)v[2] | ((uint16_t)v[3] << 8);
        }
        pos += 3 + l;
    }

    if (msg_id == QMI_VOICE_ALL_CALL_STATUS_IND && saw_call_list) {
        fprintf(stderr, "[u60-voiced] CALL_IND cid=%u st=0x%02x type=0x%02x dir=%u mode=0x%02x end_reason=%u sip=%u\n",
                best_id, best_st, best_type, best_dir, best_mode, end_reason, sip_err);
    }

    if (saw_call_list) {
        const char *num = (best_id < 16 && numbers[best_id][0]) ? numbers[best_id] : NULL;
        handle_call_table_update_locked(best_id, best_st, best_type, best_dir, best_mode, num);
    } else if (msg_id == QMI_VOICE_GET_ALL_CALL_INFO) {
        /* Empty response to Get All Call Info means zero active calls */
        if (g_qmi_state != 0)
            handle_call_table_update_locked(0, QMI_CALL_STATE_END, 0, 0, 0, NULL);
    }
}

static void qcci_voice_on_ind_pipe_readable(void) {
    if (g_qcci.ind_pipe[0] < 0) return;
    char drain[64];
    while (read(g_qcci.ind_pipe[0], drain, sizeof(drain)) > 0) {}

    for (;;) {
        QcciIndItem item;
        bool has = false;
        pthread_mutex_lock(&g_qcci.ind_lock);
        if (g_qcci.ind_cnt > 0) {
            item = g_qcci.ind_q[g_qcci.ind_r];
            g_qcci.ind_r = (g_qcci.ind_r + 1) % QCCI_IND_Q_CAP;
            g_qcci.ind_cnt--;
            has = true;
        }
        pthread_mutex_unlock(&g_qcci.ind_lock);
        if (!has) break;

        pthread_mutex_lock(&g_lock);
        parse_qmi_voice_calls_locked(item.msg_id, item.buf, item.len);
        pthread_mutex_unlock(&g_lock);
    }
}

static void qmi_voice_poll_all_calls_locked(void) {
    if (!g_qcci.voice_clnt) return;
    uint8_t rbuf[1536];
    uint32_t rlen = 0;
    if (qcci_voice_send_raw(QMI_VOICE_GET_ALL_CALL_INFO, NULL, 0, rbuf, sizeof(rbuf), &rlen, 800) == 0 && rlen >= 7) {
        parse_qmi_voice_calls_locked(QMI_VOICE_GET_ALL_CALL_INFO, rbuf, rlen);
    }
}

static void extract_uri_msisdn(const uint8_t *v, size_t l, char *out, size_t cap) {
    /* Scan printable URI list for tel:+86... or sip:+86...@ */
    char tmp[256];
    size_t o = 0;
    for (size_t i = 0; i < l && o + 1 < sizeof(tmp); i++) {
        uint8_t c = v[i];
        tmp[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : ' ';
    }
    tmp[o] = '\0';
    const char *p = strstr(tmp, "tel:");
    if (!p) p = strstr(tmp, "sip:");
    if (!p) return;
    p += 4;
    size_t k = 0;
    while (*p && (*p == '+' || isdigit((unsigned char)*p)) && k + 1 < cap)
        out[k++] = *p++;
    if (k >= 5) out[k] = '\0';
}

static void qmi_imsa_on_readable(void) {
    uint8_t rbuf[2048];
    struct sockaddr_qrtr from;
    socklen_t fl = sizeof(from);
    ssize_t n = recvfrom(g_qmi_imsa_fd, rbuf, sizeof(rbuf), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
    if (n < 7 || from.sq_port == QRTR_PORT_CTRL) return;

    uint16_t msg_id = (uint16_t)rbuf[3] | ((uint16_t)rbuf[4] << 8);
    uint16_t mlen   = (uint16_t)rbuf[5] | ((uint16_t)rbuf[6] << 8);
    size_t tlv_len  = ((size_t)7 + mlen <= (size_t)n) ? mlen : (size_t)(n - 7);

    pthread_mutex_lock(&g_lock);
    bool changed = false;
    size_t p = 0;
    if (msg_id == 0x0020 /* Get Reg Status */ || msg_id == 0x0023 /* Reg Status Ind */) {
        uint8_t status_tlv = (msg_id == 0x0020) ? 0x12 : 0x11;
        uint8_t tech_tlv   = (msg_id == 0x0020) ? 0x14 : 0x13;
        while (p + 3 <= tlv_len) {
            uint8_t t = rbuf[7 + p];
            uint16_t l = (uint16_t)rbuf[7 + p + 1] | ((uint16_t)rbuf[7 + p + 2] << 8);
            const uint8_t *v = rbuf + 7 + p + 3;
            if (p + 3 + l > tlv_len) break;
            if (t == status_tlv && l >= 4) {
                uint32_t st = (uint32_t)v[0] | ((uint32_t)v[1] << 8);
                if ((int)st != g_ims_registration_status) { g_ims_registration_status = (int)st; changed = true; }
                bool reg = (st == 2);
                if (reg != g_ims_registered) { g_ims_registered = reg; changed = true; }
            } else if (t == tech_tlv && l >= 4) {
                int nt = (int)v[0];
                if (nt != g_ims_reg_tech) { g_ims_reg_tech = nt; changed = true; }
            } else if (msg_id == 0x0020 && t == 0x15 && l >= 6) {
                char num[40] = "";
                extract_uri_msisdn(v, l, num, sizeof(num));
                if (num[0] && strcmp(num, g_own_number) != 0) {
                    snprintf(g_own_number, sizeof(g_own_number), "%s", num);
                    changed = true;
                }
            }
            p += 3 + l;
        }
    } else if (msg_id == 0x0021 /* Get Svc Status */ || msg_id == 0x0024 /* Svc Status Ind */) {
        uint8_t sms_tlv  = (msg_id == 0x0021) ? 0x10 : 0x10;
        uint8_t voip_tlv = (msg_id == 0x0021) ? 0x11 : 0x11;
        uint8_t vrat_tlv = (msg_id == 0x0021) ? 0x14 : 0x14;
        while (p + 3 <= tlv_len) {
            uint8_t t = rbuf[7 + p];
            uint16_t l = (uint16_t)rbuf[7 + p + 1] | ((uint16_t)rbuf[7 + p + 2] << 8);
            const uint8_t *v = rbuf + 7 + p + 3;
            if (p + 3 + l > tlv_len) break;
            if (t == sms_tlv && l >= 4) {
                bool sf = (v[0] == 2);
                if (sf != g_ims_sms_full) { g_ims_sms_full = sf; changed = true; }
            } else if (t == voip_tlv && l >= 4) {
                /* 2 = IMSA_FULL_SERVICE_V01 (do NOT treat 1=LIMITED_SERVICE as VoNR ready!) */
                bool vf = (v[0] == 2);
                if (vf != g_ims_voice_full) { g_ims_voice_full = vf; changed = true; }
            } else if (t == vrat_tlv && l >= 4) {
                int vr = (int)v[0];
                if (vr != g_ims_voip_rat) { g_ims_voip_rat = vr; changed = true; }
            }
            p += 3 + l;
        }
    }
    if (changed) publish_state_locked(true);
    pthread_mutex_unlock(&g_lock);
}

static void qmi_imsa_poll_status(void) {
    if (g_qmi_imsa_fd < 0) return;
    qmi_send_async(g_qmi_imsa_fd, g_qmi_imsa_node, g_qmi_imsa_port, g_qmi_imsa_txn++, 0x0020, NULL, 0);
    qmi_send_async(g_qmi_imsa_fd, g_qmi_imsa_node, g_qmi_imsa_port, g_qmi_imsa_txn++, 0x0021, NULL, 0);
}

/* IMSS GET (0x0090) and SET (0x008F) use shifted TLV IDs because GET prefixes TLV 0x10 (settings_resp).
 * Bind once and accept only replies from this endpoint for this transaction. */
static int imss_field(const uint8_t *p, size_t left, uint8_t id, size_t width) {
    while (left >= 3) {
        size_t n = p[1] | ((size_t)p[2] << 8);
        if (n > left - 3) break;
        if (p[0] == id && n == width) {
            if (n == 1) return p[3];
            if (n == 4 && !p[4] && !p[5] && !p[6]) return p[3];
            return -1;
        }
        p += 3 + n;
        left -= 3 + n;
    }
    return -1;
}

static bool imss_field_u64(const uint8_t *p, size_t left, uint8_t id, uint64_t *out) {
    while (left >= 3) {
        size_t n = p[1] | ((size_t)p[2] << 8);
        if (n > left - 3) break;
        if (p[0] == id && n == 8) {
            uint64_t v = 0;
            for (size_t i = 0; i < 8; i++)
                v |= ((uint64_t)p[3 + i]) << (8 * i);
            *out = v;
            return true;
        }
        p += 3 + n;
        left -= 3 + n;
    }
    return false;
}

static int imss_request(int fd, uint32_t node, uint32_t port, uint16_t txn,
                        uint16_t msg, const uint8_t *req, size_t len, uint8_t reply[1024]) {
    if (qmi_send_async(fd, node, port, txn, msg, req, (uint16_t)len) < 0) return -1;
    uint64_t end = mono_ms() + 1500;
    for (;;) {
        uint64_t now = mono_ms();
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (now >= end || poll(&pfd, 1, (int)(end - now)) <= 0) return -1;
        struct sockaddr_qrtr src;
        socklen_t alen = sizeof(src);
        ssize_t n = recvfrom(fd, reply, 1024, MSG_DONTWAIT, (struct sockaddr *)&src, &alen);
        if (n < 7 || src.sq_node != node || src.sq_port != port || reply[0] != 2 ||
            (reply[1] | (reply[2] << 8)) != txn || (reply[3] | (reply[4] << 8)) != msg) continue;
        unsigned body = reply[5] | ((unsigned)reply[6] << 8);
        if (body != (size_t)n - 7 || imss_field(reply + 7, body, 2, 4) != 0) return -1;
        return (int)body;
    }
}

enum imss_action {
    IMSS_READ, IMSS_ENABLE_REGISTRATION, IMSS_RESTART_REGISTRATION, IMSS_PROVISION_VOICE
};

static int qmi_imss_registration(enum imss_action action) {
    uint32_t node = 0, port = 0;
    int fd = qrtr_open_service(QMI_SVC_IMSS, &node, &port);
    if (fd < 0) return -1;
    uint8_t reply[1024], bind[] = { 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
    int len = -1;
    if (imss_request(fd, node, port, 1, 0x0098 /* IMSS_BIND_SUBSCRIPTION */, bind, sizeof(bind), reply) >= 0)
        len = imss_request(fd, node, port, 2, 0x0090 /* GET_IMS_SERVICE_ENABLE_CONFIG */, NULL, 0, reply);
    if (len < 0) {
        if (action == IMSS_PROVISION_VOICE) {
            /* Early-boot fallback: ensure VOLTE|SMS service mask (0x13) and UT (0x16) are provisioned */
            uint8_t cfg1[11] = { 0x13, 0x08, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
            uint8_t cfg2[4]  = { 0x16, 0x01, 0x00, 0x01 };
            qmi_send_async(fd, node, port, 3, 0x008F, cfg1, sizeof(cfg1));
            usleep(30000);
            qmi_send_async(fd, node, port, 4, 0x008F, cfg2, sizeof(cfg2));
            usleep(30000);
        } else {
            fprintf(stderr, "[u60-voiced] IMSS settings unavailable\n");
        }
        close(fd);
        return -1;
    }
    /* Change only settings that the modem reports as available and disabled/blocked. */
    const struct { uint8_t get, set, width, from, to; bool manage; } fields[] = {
        { 0x19, 0x18, 1, 0, 1, action != IMSS_READ },            /* IMS registration master switch */
        { 0x11, 0x10, 1, 0, 1, action == IMSS_PROVISION_VOICE }, /* VoLTE / VoNR VoIP calling */
        { 0x12, 0x11, 1, 0, 1, action == IMSS_PROVISION_VOICE }, /* VT / Sub0 enablement byte 2 */
        { 0x17, 0x16, 1, 0, 1, action == IMSS_PROVISION_VOICE }, /* XCAP / UT supplementary services */
        { 0x2c, 0x2b, 1, 0, 1, action == IMSS_PROVISION_VOICE }, /* Sub0 VoNR service enablement */
        { 0x2e, 0x2d, 1, 0, 1, action == IMSS_PROVISION_VOICE }, /* VoNR master toggle */
    };
    bool wrote = false;
    uint8_t result[1024];
    if (action == IMSS_RESTART_REGISTRATION && imss_field(reply + 7, (size_t)len, 0x19, 1) == 1) {
        uint8_t toggle[] = { 0x18, 1, 0, 0 };
        imss_request(fd, node, port, 9, 0x008F, toggle, sizeof(toggle), result);
        sleep(1);
        /* Always restore the enabled setting, including after an ambiguous disable reply. */
        toggle[3] = 1;
        if (imss_request(fd, node, port, 10, 0x008F, toggle, sizeof(toggle), result) < 0)
            imss_request(fd, node, port, 11, 0x008F, toggle, sizeof(toggle), result);
        wrote = true;
    }
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (!fields[i].manage ||
            imss_field(reply + 7, (size_t)len, fields[i].get, fields[i].width) != fields[i].from) continue;
        uint8_t req[] = { fields[i].set, fields[i].width, 0, fields[i].to, 0, 0, 0 };
        wrote = true;
        if (imss_request(fd, node, port, (uint16_t)(3 + i), 0x008F, req, 3 + fields[i].width, result) < 0)
            fprintf(stderr, "[u60-voiced] IMSS setting 0x%02x was not confirmed\n", fields[i].set);
    }
    if (action == IMSS_PROVISION_VOICE) {
        /* Clear MiFi data-card call_mode_pref=4 block in GET 0x16 (SET 0x15) and GET 0x27 (SET 0x26) */
        if (imss_field(reply + 7, (size_t)len, 0x16, 4) > 0) {
            uint8_t creq[7] = { 0x15, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
            wrote = true;
            imss_request(fd, node, port, 12, 0x008F, creq, sizeof(creq), result);
        }
        if (imss_field(reply + 7, (size_t)len, 0x27, 4) > 0) {
            uint8_t creq2[7] = { 0x26, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
            wrote = true;
            imss_request(fd, node, port, 13, 0x008F, creq2, sizeof(creq2), result);
        }
        uint64_t svc_mask = 0;
        if (!imss_field_u64(reply + 7, (size_t)len, 0x14, &svc_mask) || (svc_mask & 0x03ULL) != 0x03ULL) {
            uint64_t want = svc_mask | 0x03ULL;
            uint8_t mreq[11] = {
                0x13, 0x08, 0x00,
                (uint8_t)(want & 0xFF), (uint8_t)((want >> 8) & 0xFF),
                (uint8_t)((want >> 16) & 0xFF), (uint8_t)((want >> 24) & 0xFF),
                (uint8_t)((want >> 32) & 0xFF), (uint8_t)((want >> 40) & 0xFF),
                (uint8_t)((want >> 48) & 0xFF), (uint8_t)((want >> 56) & 0xFF)
            };
            wrote = true;
            imss_request(fd, node, port, 7, 0x008F, mreq, sizeof(mreq), result);
        }
    }
    if (wrote)
        len = imss_request(fd, node, port, 8, 0x0090, NULL, 0, reply);
    int enabled = len < 0 ? -1 : imss_field(reply + 7, (size_t)len, 0x19, 1);
    close(fd);
    return (enabled == 0 || enabled == 1) ? enabled : -1;
}

static void qmi_open_all(void) {
    if (!g_qcci.voice_clnt && qcci_init_syms()) {
        if (!g_qcci.voice_svc_obj) {
            /* Exact SDX75 schema version verified from stock qmi_simple_ril_test (2, 0x9c, 6) */
            g_qcci.voice_svc_obj = g_qcci.get_voice_obj(2, 0x9c, 6);
        }
        if (g_qcci.voice_svc_obj) {
            memset(g_qcci.os_params, 0, sizeof(g_qcci.os_params));
            void *clnt = NULL;
            int rc = g_qcci.init_instance(g_qcci.voice_svc_obj, 0,
                                          qcci_voice_ind_cb, NULL,
                                          g_qcci.os_params, 2000, &clnt);
            if (rc != 0 || !clnt) {
                memset(g_qcci.os_params, 0, sizeof(g_qcci.os_params));
                clnt = NULL;
                rc = g_qcci.init_instance(g_qcci.voice_svc_obj, 0xFFFFu /* QMI_CLIENT_INSTANCE_ANY */,
                                          qcci_voice_ind_cb, NULL,
                                          g_qcci.os_params, 2000, &clnt);
            }
            if (rc == 0 && clnt) {
                g_qcci.voice_clnt = clnt;
                fprintf(stderr, "[u60-voiced] QCCI QMI_VOICE client connected\n");
                qmi_voice_poll_all_calls_locked();
            } else {
                fprintf(stderr, "[u60-voiced] qmi_client_init_instance(VOICE) failed: rc=%d\n", rc);
            }
        }
    }
    if (g_qmi_imsa_fd < 0) {
        qmi_imss_registration(IMSS_PROVISION_VOICE);
        g_qmi_imsa_fd = qrtr_open_service(QMI_SVC_IMSA, &g_qmi_imsa_node, &g_qmi_imsa_port);
        if (g_qmi_imsa_fd >= 0) {
            uint8_t bind_tlv[7] = { 0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
            uint8_t ind_tlv[]   = { 0x10, 0x01, 0x00, 0x01, 0x11, 0x01, 0x00, 0x01 };
            qmi_send_async(g_qmi_imsa_fd, g_qmi_imsa_node, g_qmi_imsa_port, g_qmi_imsa_txn++, 0x0033, bind_tlv, 7);
            usleep(40000);
            qmi_send_async(g_qmi_imsa_fd, g_qmi_imsa_node, g_qmi_imsa_port, g_qmi_imsa_txn++, 0x0022, ind_tlv, sizeof(ind_tlv));
            qmi_imsa_poll_status();
        }
    }
}

static void qmi_close_all(void) {
    if (g_qcci.voice_clnt && g_qcci.release) {
        void *c = g_qcci.voice_clnt;
        g_qcci.voice_clnt = NULL;
        g_qcci.release(c);
    }
    if (g_qmi_imsa_fd >= 0) { close(g_qmi_imsa_fd); g_qmi_imsa_fd = -1; }
}

static void qmi_nas_set_usage_pref(bool voice_centric) {
    uint32_t n_node = 0, n_port = 0;
    int fd = qrtr_open_service(0x03 /* QMI_SVC_NAS */, &n_node, &n_port);
    if (fd < 0) return;
    uint8_t tlvs[11] = {
        0x17, 0x01, 0x00, 0x01, /* Change Duration: Permanent */
        0x21, 0x04, 0x00, (uint8_t)(voice_centric ? 1 : 2), 0x00, 0x00, 0x00 /* Usage Preference */
    };
    qmi_send_async(fd, n_node, n_port, 1, 0x0033 /* Set System Selection Preference */, tlvs, sizeof(tlvs));
    usleep(80000);
    close(fd);
}

static bool modem_dial_locked(const char *raw_num, char *err, size_t err_sz) {
    if (!g_cfg.enabled) {
        snprintf(err, err_sz, "语音总开关已关闭，请先开启语音通话功能");
        return false;
    }
    if (!g_qcci.voice_clnt) {
        qmi_open_all();
        if (!g_qcci.voice_clnt) {
            snprintf(err, err_sz, "QMI_VOICE 服务尚未就绪");
            return false;
        }
    }
    if (g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) {
        snprintf(err, err_sz, "当前已有通话正在进行中");
        return false;
    }
    char num[40];
    sanitize_phone_number(raw_num, num, sizeof(num));
    size_t nlen = strlen(num);
    if (nlen == 0 || nlen > 32) {
        snprintf(err, err_sz, "请输入有效的电话号码");
        return false;
    }

    /* Send QMI_VOICE_DIAL_CALL (0x0020) via raw QCCI TLVs:
     * Attempt 1 (when IMS VoNR/VoLTE ready): TLV 0x01 (number) + TLV 0x10 = 0x02 (CALL_TYPE_VOICE_IP_V02)
     * Attempt 2 (fallback): TLV 0x01 (number) only (CALL_TYPE_VOICE_V02 automatic domain selection) */
    uint8_t dial_cid = 0;
    uint16_t qerr = 0;
    int transport_error = 0;
    bool dial_ok = false;

    for (int pass = (g_ims_voice_full ? 0 : 1); pass < 2 && !dial_ok; pass++) {
        uint8_t req_tlv[64];
        uint32_t tlen = 0;
        req_tlv[tlen++] = 0x01;
        req_tlv[tlen++] = (uint8_t)(nlen & 0xFF);
        req_tlv[tlen++] = (uint8_t)(nlen >> 8);
        memcpy(req_tlv + tlen, num, nlen);
        tlen += (uint32_t)nlen;

        if (pass == 0) {
            /* CALL_TYPE_VOICE_IP_V02 = 0x02 (NOT 0x08!) */
            req_tlv[tlen++] = 0x10;
            req_tlv[tlen++] = 0x01;
            req_tlv[tlen++] = 0x00;
            req_tlv[tlen++] = 0x02;
        }

        uint8_t rbuf[256];
        uint32_t rlen = 0;
        int rc = qcci_voice_send_raw(QMI_VOICE_DIAL_CALL, req_tlv, tlen, rbuf, sizeof(rbuf), &rlen, 10000);
        uint16_t p_res = 0, p_err = 0;
        bool got_result = false;
        uint8_t p_cid = 0;
        size_t rp = 0;
        while (rc == 0 && rp + 3 <= rlen) {
            uint8_t rt = rbuf[rp];
            uint16_t rl = (uint16_t)rbuf[rp + 1] | ((uint16_t)rbuf[rp + 2] << 8);
            const uint8_t *rv = rbuf + rp + 3;
            if (rp + 3 + rl > rlen) break;
            if (rt == 0x02 && rl >= 4) {
                got_result = true;
                p_res = (uint16_t)rv[0] | ((uint16_t)rv[1] << 8);
                p_err = (uint16_t)rv[2] | ((uint16_t)rv[3] << 8);
            } else if (rt == 0x10 && rl >= 1) {
                p_cid = rv[0];
            }
            rp += 3 + rl;
        }
        fprintf(stderr, "[u60-voiced] QCCI Dial pass=%d rc=%d res=%u qerr=%u cid=%u rlen=%u\n",
                pass, rc, p_res, p_err, p_cid, rlen);
        if (rc == 0 && got_result && p_res == 0) {
            dial_ok = true;
            dial_cid = p_cid;
        } else {
            transport_error = rc != 0 ? rc : (got_result ? 0 : -EBADMSG);
            qerr = p_err;
            if (transport_error || (qerr != 0x5a && qerr != 0x5e)) break;
        }
    }

    if (!dial_ok) {
        usleep(80000);
        for (;;) {
            QcciIndItem item;
            bool has = false;
            pthread_mutex_lock(&g_qcci.ind_lock);
            if (g_qcci.ind_cnt > 0) {
                item = g_qcci.ind_q[g_qcci.ind_r];
                g_qcci.ind_r = (g_qcci.ind_r + 1) % QCCI_IND_Q_CAP;
                g_qcci.ind_cnt--;
                has = true;
            }
            pthread_mutex_unlock(&g_qcci.ind_lock);
            if (!has) break;
            parse_qmi_voice_calls_locked(item.msg_id, item.buf, item.len);
        }
        if (!g_call_id && transport_error) qmi_voice_poll_all_calls_locked();
        if (g_call_id && g_qmi_state && g_qmi_state != QMI_CALL_STATE_END &&
            !strcmp(g_call_dir, "out") && (!g_remote_num[0] || !strcmp(g_remote_num, num))) {
            g_last_error[0] = '\0';
            publish_state_locked(true);
            return true;
        }
        if (transport_error == -3)
            snprintf(g_last_error, sizeof(g_last_error), "拨号响应超时 (QCCI -3)，尚未确认接通");
        else if (transport_error)
            snprintf(g_last_error, sizeof(g_last_error), "QMI VOICE 传输或回复异常 (%d)", transport_error);
        else if (qerr == 0x5a)
            snprintf(g_last_error, sizeof(g_last_error), "呼叫未接通：当前基带状态不支持拨号 (QMI 0x5a)，IMS 语音%s",
                     g_ims_voice_full ? "已就绪" : "未就绪");
        else
            snprintf(g_last_error, sizeof(g_last_error), "呼叫未接通 (QMI VOICE 错误码 0x%02x)", qerr);
        snprintf(err, err_sz, "%s", g_last_error);
        publish_state_locked(true);
        return false;
    }

    g_last_error[0] = '\0';
    g_vm_phase = VM_PHASE_NONE;
    g_dial_voip_pending = false;
    if (dial_cid > 0)
        g_call_id = dial_cid;
    g_qmi_state = QMI_CALL_STATE_ORIGINATION;
    snprintf(g_call_state, sizeof(g_call_state), "dialing");
    snprintf(g_call_dir, sizeof(g_call_dir), "out");
    snprintf(g_remote_num, sizeof(g_remote_num), "%s", num);
    snprintf(g_call_rat, sizeof(g_call_rat), "%s",
             g_ims_voice_full ? ims_voice_access() : "CS");
    g_call_ring_ts = time(NULL);
    g_call_ever_answered = false;
    g_call_local_ended = false;
    g_muted = false;
    publish_state_locked(true);
    return true;
}

static bool modem_answer_locked(char *err, size_t err_sz) {
    /* Live Call Screening Takeover: if voicemail already answered, abort VM recording and hand call to user! */
    if (g_qmi_state == QMI_CALL_STATE_CONVERSATION && g_vm_phase != VM_PHASE_NONE) {
        vm_abort_discard();
        publish_state_locked(true);
        return true;
    }
    if (!g_qcci.voice_clnt || g_call_id == 0) {
        snprintf(err, err_sz, "当前没有可接听的来电");
        return false;
    }
    uint32_t req_len  = qcci_voice_msg_len(0, QMI_VOICE_ANSWER_CALL, 0x240u);
    uint32_t resp_len = qcci_voice_msg_len(1, QMI_VOICE_ANSWER_CALL, 64u);
    if (req_len < 16) req_len = 0x240u;
    if (resp_len < 16) resp_len = 64u;
    uint8_t *req  = calloc(1, req_len);
    uint8_t *resp = calloc(1, resp_len);
    if (!req || !resp) {
        free(req);
        free(resp);
        snprintf(err, err_sz, "内存不足");
        return false;
    }
    req[0] = g_call_id;
    uint16_t qerr = 0;
    int rc = qcci_voice_send_struct(QMI_VOICE_ANSWER_CALL, req, req_len, resp, resp_len, 2000, &qerr);
    free(req);
    free(resp);
    if (rc != 0) {
        fprintf(stderr, "[u60-voiced] QCCI Answer Call failed: rc=%d qmi_err=%u\n", rc, qerr);
        snprintf(err, err_sz, "接听失败 (0x%02x)", qerr);
        return false;
    }
    return true;
}

static void qcci_manage_calls_locked(uint32_t sups_type, uint8_t cid) {
    if (!g_qcci.voice_clnt) return;
    uint32_t req_len  = qcci_voice_msg_len(0, QMI_VOICE_MANAGE_CALLS, 12u);
    uint32_t resp_len = qcci_voice_msg_len(1, QMI_VOICE_MANAGE_CALLS, 64u);
    if (req_len < 12) req_len = 12u;
    if (resp_len < 16) resp_len = 64u;
    uint8_t *req  = calloc(1, req_len);
    uint8_t *resp = calloc(1, resp_len);
    if (!req || !resp) { free(req); free(resp); return; }
    memcpy(req + 0, &sups_type, 4);
    if (cid > 0) {
        req[4] = 1;
        req[5] = cid;
    }
    qcci_voice_send_struct(QMI_VOICE_MANAGE_CALLS, req, req_len, resp, resp_len, 1500, NULL);
    free(req);
    free(resp);
}

static bool modem_hangup_locked(char *err, size_t err_sz) {
    if (!g_qcci.voice_clnt) {
        snprintf(err, err_sz, "QMI_VOICE 未连接");
        return false;
    }
    g_call_local_ended = true;
    if (g_call_id > 0) {
        if (g_qmi_state == QMI_CALL_STATE_SETUP) {
            uint8_t sa_rej[8] = { 0x01, 0x01, 0x00, g_call_id, 0x10, 0x01, 0x00, 0x01 /* REJECT */ };
            qcci_voice_send_raw(QMI_VOICE_SETUP_ANSWER, sa_rej, sizeof(sa_rej), NULL, 0, NULL, 500);
        }
        uint32_t req_len  = qcci_voice_msg_len(0, QMI_VOICE_END_CALL, 8u);
        uint32_t resp_len = qcci_voice_msg_len(1, QMI_VOICE_END_CALL, 64u);
        if (req_len < 8) req_len = 8u;
        if (resp_len < 16) resp_len = 64u;
        uint8_t *req  = calloc(1, req_len);
        uint8_t *resp = calloc(1, resp_len);
        if (req && resp) {
            req[0] = g_call_id;
            qcci_voice_send_struct(QMI_VOICE_END_CALL, req, req_len, resp, resp_len, 1500, NULL);
        }
        free(req);
        free(resp);
        if (g_qmi_state == QMI_CALL_STATE_INCOMING || g_qmi_state == QMI_CALL_STATE_WAITING) {
            /* Also send SUPS RELEASE_HELD_OR_WAITING (0x01) for 3GPP MT call rejection */
            qcci_manage_calls_locked(0x01u, 0);
        }
    } else {
        qcci_manage_calls_locked(0x08u /* END_ALL_CALLS */, 0);
    }
    return true;
}

static bool modem_send_dtmf_locked(char digit) {
    if (!g_qcci.voice_clnt || g_call_id == 0) return false;
    if (!((digit >= '0' && digit <= '9') || digit == '*' || digit == '#' || (digit >= 'A' && digit <= 'D')))
        return false;
    uint8_t tlv[5] = { 0x01, 0x02, 0x00, g_call_id, (uint8_t)digit };
    if (qcci_voice_send_raw(QMI_VOICE_START_CONT_DTMF, tlv, sizeof(tlv), NULL, 0, NULL, 500) != 0)
        return false;
    g_dtmf_call_id = g_call_id;
    g_dtmf_stop_ms = mono_ms() + 140;
    return true;
}

static void modem_dtmf_tick_locked(uint64_t now_ms) {
    if (g_dtmf_stop_ms != 0 && now_ms >= g_dtmf_stop_ms) {
        g_dtmf_stop_ms = 0;
        if (g_qcci.voice_clnt && g_dtmf_call_id > 0) {
            uint8_t tlv[4] = { 0x01, 0x01, 0x00, g_dtmf_call_id };
            qcci_voice_send_raw(QMI_VOICE_STOP_CONT_DTMF, tlv, sizeof(tlv), NULL, 0, NULL, 500);
        }
    }
}

/* -------------------- Standard SIP (RFC 3261) & RTP / RFC 4733 Engine -------------------- */
static void discover_local_ip_for_peer(const struct sockaddr_storage *peer, socklen_t plen, char *out_ip, size_t cap, bool *is_v6) {
    *is_v6 = false;
    snprintf(out_ip, cap, "192.168.0.1");
    if (!peer || plen == 0) return;

    if (peer->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)peer;
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
            struct sockaddr_in v4;
            memset(&v4, 0, sizeof(v4));
            v4.sin_family = AF_INET;
            v4.sin_port = s6->sin6_port;
            memcpy(&v4.sin_addr, s6->sin6_addr.s6_addr + 12, 4);
            int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                if (connect(fd, (struct sockaddr *)&v4, sizeof(v4)) == 0) {
                    struct sockaddr_in loc;
                    socklen_t ll = sizeof(loc);
                    if (getsockname(fd, (struct sockaddr *)&loc, &ll) == 0)
                        inet_ntop(AF_INET, &loc.sin_addr, out_ip, (socklen_t)cap);
                }
                close(fd);
            }
            return;
        }
        *is_v6 = true;
        int fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            if (connect(fd, (const struct sockaddr *)peer, plen) == 0) {
                struct sockaddr_in6 loc;
                socklen_t ll = sizeof(loc);
                if (getsockname(fd, (struct sockaddr *)&loc, &ll) == 0)
                    inet_ntop(AF_INET6, &loc.sin6_addr, out_ip, (socklen_t)cap);
            }
            close(fd);
        }
    } else if (peer->ss_family == AF_INET) {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            if (connect(fd, (const struct sockaddr *)peer, plen) == 0) {
                struct sockaddr_in loc;
                socklen_t ll = sizeof(loc);
                if (getsockname(fd, (struct sockaddr *)&loc, &ll) == 0)
                    inet_ntop(AF_INET, &loc.sin_addr, out_ip, (socklen_t)cap);
            }
            close(fd);
        }
    }
}

static void format_sockaddr_ip_port(const struct sockaddr_storage *ss, char *ip_out, size_t ip_cap, uint16_t *port_out) {
    ip_out[0] = '\0';
    *port_out = 0;
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        *port_out = ntohs(s6->sin6_port);
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
            struct in_addr a4;
            memcpy(&a4, s6->sin6_addr.s6_addr + 12, 4);
            inet_ntop(AF_INET, &a4, ip_out, (socklen_t)ip_cap);
        } else {
            inet_ntop(AF_INET6, &s6->sin6_addr, ip_out, (socklen_t)ip_cap);
        }
    } else if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        *port_out = ntohs(s4->sin_port);
        inet_ntop(AF_INET, &s4->sin_addr, ip_out, (socklen_t)ip_cap);
    }
}

static bool sockaddr_same_ip(const struct sockaddr_storage *a, const struct sockaddr_storage *b) {
    char ipa[64], ipb[64];
    uint16_t pa = 0, pb = 0;
    format_sockaddr_ip_port(a, ipa, sizeof(ipa), &pa);
    format_sockaddr_ip_port(b, ipb, sizeof(ipb), &pb);
    return ipa[0] != '\0' && strcmp(ipa, ipb) == 0;
}

static int bind_udp_dualstack(int port) {
    int fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int zero = 0, one = 1;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (access("/sys/class/net/br-lan", F_OK) == 0)
            setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "br-lan", 6);
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((uint16_t)port);
        a6.sin6_addr = in6addr_any;
        if (bind(fd, (struct sockaddr *)&a6, sizeof(a6)) == 0)
            return fd;
        close(fd);
    }
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (access("/sys/class/net/br-lan", F_OK) == 0)
            setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "br-lan", 6);
        struct sockaddr_in a4;
        memset(&a4, 0, sizeof(a4));
        a4.sin_family = AF_INET;
        a4.sin_port = htons((uint16_t)port);
        a4.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) == 0)
            return fd;
        close(fd);
    }
    return -1;
}

static void sip_refresh_nonce_locked(void) {
    time_t now = time(NULL);
    if (g_sip_nonce[0] == '\0') {
        gen_random_alnum(g_sip_nonce, 25);
        g_sip_nonce_ts = now;
    } else if (now - g_sip_nonce_ts >= 1800) {
        snprintf(g_sip_prev_nonce, sizeof(g_sip_prev_nonce), "%s", g_sip_nonce);
        gen_random_alnum(g_sip_nonce, 25);
        g_sip_nonce_ts = now;
    }
}

static void sip_open_sockets_locked(void) {
    if (!g_cfg.enabled || !g_cfg.sip_enabled) return;
    sip_refresh_nonce_locked();
    if (g_sip_fd < 0) g_sip_fd = bind_udp_dualstack(g_cfg.sip_port);
    if (g_rtp_fd < 0) g_rtp_fd = bind_udp_dualstack(g_cfg.rtp_port);
}

/* One active call. Keep the two INVITE directions separate: the peer
 * may re-INVITE even when we originated the dialog. All under g_lock. */
static char g_local_invite_via[160];
static char g_invite_ack[1536];
static int g_ack_code;
static uint64_t g_ack_expires;
static struct {
    char reply[2048], via[320], from[256], to[320];
    uint32_t seq;
    uint64_t next, expires;
    unsigned delay_ms;
} g_invite_ok;

static void sip_reset_invites(void) {
    g_local_invite_via[0] = g_invite_ack[0] = '\0';
    memset(&g_invite_ok, 0, sizeof(g_invite_ok));
}

static bool sip_cseq(const char *s, const char *method, uint32_t *seq) {
    if (!isdigit((unsigned char)*s)) return false;
    char *end;
    unsigned long value = strtoul(s, &end, 10);
    if (value > 0x7fffffffUL || (*end != ' ' && *end != '\t')) return false;
    end += strspn(end, " \t");
    size_t n = strlen(method);
    if (strncmp(end, method, n)) return false;
    end += n;
    if (end[strspn(end, " \t")]) return false;
    *seq = (uint32_t)value;
    return true;
}

static bool sip_same_param(const char *a, const char *b, const char *key) {
    a = strcasestr(a, key);
    b = strcasestr(b, key);
    if (!a || !b) return false;
    a += strlen(key);
    b += strlen(key);
    size_t n = strcspn(a, ";, \t");
    return n && n == strcspn(b, ";, \t") && !strncmp(a, b, n);
}

static bool sip_same_via(const char *a, const char *b) {
    /* Ignore received/rport decoration, compare sent-by and case-sensitive branch. */
    size_t n = strcspn(a, ";,");
    return n && n == strcspn(b, ";,") && !strncasecmp(a, b, n) &&
           sip_same_param(a, b, ";branch=");
}

static void sip_close_sockets_locked(void) {
    if (g_sip_fd >= 0) { close(g_sip_fd); g_sip_fd = -1; }
    if (g_rtp_fd >= 0) { close(g_rtp_fd); g_rtp_fd = -1; }
    sip_reset_invites();
    g_sip_reg_exp = 0;
    g_sip_reg_alen = 0;
    g_sip_dlg = SIP_DLG_NONE;
    rtp_rx_reset();
    g_rtp_peer_alen = 0;
}

static bool sip_get_hdr(const char *msg, const char *name, const char *short_name, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = msg;
    size_t nlen = strlen(name);
    size_t slen = short_name ? strlen(short_name) : 0;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        const char *val = NULL;
        if (llen > nlen && strncasecmp(p, name, nlen) == 0 && (p[nlen] == ':' || p[nlen] == ' ')) {
            val = strchr(p + nlen, ':');
        } else if (slen && llen > slen && strncasecmp(p, short_name, slen) == 0 && (p[slen] == ':' || p[slen] == ' ')) {
            val = strchr(p + slen, ':');
        }
        if (val && val < p + llen) {
            val++;
            while (val < p + llen && (*val == ' ' || *val == '\t')) val++;
            size_t vlen = (size_t)(p + llen - val);
            if (vlen >= cap) vlen = cap - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return true;
        }
        if (!eol) break;
        p = eol + 2;
        if (p[0] == '\r' && p[1] == '\n') break;
    }
    return false;
}

static bool extract_auth_param(const char *hdr, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = hdr;
    while ((p = strcasestr(p, key)) != NULL) {
        if (p > hdr && isalnum((unsigned char)p[-1])) { p += klen; continue; }
        const char *q = p + klen;
        while (*q == ' ') q++;
        if (*q != '=') { p += klen; continue; }
        q++;
        while (*q == ' ') q++;
        size_t o = 0;
        if (*q == '"') {
            q++;
            while (*q && *q != '"' && o + 1 < cap) out[o++] = *q++;
        } else {
            while (*q && *q != ',' && *q != ' ' && *q != '\r' && *q != '\n' && o + 1 < cap)
                out[o++] = *q++;
        }
        out[o] = '\0';
        return true;
    }
    return false;
}

static bool sip_check_auth_locked(const char *msg, const char *method) {
    if (g_cfg.sip_lan_trust) return true;
    sip_refresh_nonce_locked();
    char auth[512];
    if (!sip_get_hdr(msg, "Authorization", NULL, auth, sizeof(auth)) &&
        !sip_get_hdr(msg, "Proxy-Authorization", NULL, auth, sizeof(auth)))
        return false;

    char user[64], realm[64], nonce[64], uri[160], resp[64], qop[32], nc[32], cnonce[64];
    extract_auth_param(auth, "username", user, sizeof(user));
    extract_auth_param(auth, "realm", realm, sizeof(realm));
    extract_auth_param(auth, "nonce", nonce, sizeof(nonce));
    extract_auth_param(auth, "uri", uri, sizeof(uri));
    extract_auth_param(auth, "response", resp, sizeof(resp));
    extract_auth_param(auth, "qop", qop, sizeof(qop));
    extract_auth_param(auth, "nc", nc, sizeof(nc));
    extract_auth_param(auth, "cnonce", cnonce, sizeof(cnonce));

    if (strcmp(user, g_cfg.sip_user) != 0 || resp[0] == '\0' || nonce[0] == '\0')
        return false;
    if (strcmp(nonce, g_sip_nonce) != 0 &&
        (g_sip_prev_nonce[0] == '\0' || strcmp(nonce, g_sip_prev_nonce) != 0))
        return false;

    char s1[256], ha1[33], s2[256], ha2[33], s3[384], expected[33];
    snprintf(s1, sizeof(s1), "%s:%s:%s", g_cfg.sip_user, realm[0] ? realm : "u60.lan", g_cfg.sip_pass);
    md5_hex(s1, ha1);
    snprintf(s2, sizeof(s2), "%s:%s", method, uri);
    md5_hex(s2, ha2);
    if (qop[0] != '\0')
        snprintf(s3, sizeof(s3), "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, qop, ha2);
    else
        snprintf(s3, sizeof(s3), "%s:%s:%s", ha1, nonce, ha2);
    md5_hex(s3, expected);
    return (strcasecmp(resp, expected) == 0);
}

static const char *rtp_pt_name(int pt) {
    if (pt == 9) return "G722";
    if (pt == 8) return "PCMA";
    return "PCMU";
}

static int build_local_sdp_locked(const struct sockaddr_storage *peer, socklen_t plen, char *sdp, size_t cap) {
    char lip[64];
    bool v6 = false;
    discover_local_ip_for_peer(peer, plen, lip, sizeof(lip), &v6);
    const char *af = v6 ? "IP6" : "IP4";
    int pt1 = (g_rtp_pt == 9 || g_rtp_pt == 8 || g_rtp_pt == 0) ? g_rtp_pt : 9;
    int pt2 = (pt1 == 9) ? 8 : 9;
    int pt3 = (pt1 == 0 || pt2 == 0) ? 8 : 0;
    return snprintf(sdp, cap,
        "v=0\r\n"
        "o=u60voiced 1000 1000 IN %s %s\r\n"
        "s=U60Pro VoNR HD\r\n"
        "c=IN %s %s\r\n"
        "t=0 0\r\n"
        "m=audio %d RTP/AVP %d %d %d 101\r\n"
        "a=rtpmap:%d %s/8000\r\n"
        "a=rtpmap:%d %s/8000\r\n"
        "a=rtpmap:%d %s/8000\r\n"
        "a=rtpmap:101 telephone-event/8000\r\n"
        "a=fmtp:101 0-15\r\n"
        "a=ptime:20\r\n"
        "a=sendrecv\r\n",
        af, lip, af, lip, g_cfg.rtp_port,
        pt1, pt2, pt3,
        pt1, rtp_pt_name(pt1),
        pt2, rtp_pt_name(pt2),
        pt3, rtp_pt_name(pt3));
}

static bool parse_remote_sdp_locked(const char *body, const struct sockaddr_storage *fallback_peer, socklen_t fplen) {
    if (!body) return false;
    int rport = 0;
    int chosen_pt = -1;
    char cip[64] = "";
    bool is_ip6 = false;

    const char *c_line = strstr(body, "c=IN IP4 ");
    if (c_line) {
        c_line += 9;
        size_t i = 0;
        while (c_line[i] && c_line[i] != '\r' && c_line[i] != '\n' && c_line[i] != ' ' && i + 1 < sizeof(cip)) {
            cip[i] = c_line[i]; i++;
        }
        cip[i] = '\0';
    } else if ((c_line = strstr(body, "c=IN IP6 ")) != NULL) {
        is_ip6 = true;
        c_line += 9;
        size_t i = 0;
        while (c_line[i] && c_line[i] != '\r' && c_line[i] != '\n' && c_line[i] != ' ' && i + 1 < sizeof(cip)) {
            cip[i] = c_line[i]; i++;
        }
        cip[i] = '\0';
    }

    /* Scan all m=audio lines so dual SRTP+RTP offers (RTP/SAVP + RTP/AVP) pick cleartext RTP/AVP */
    const char *scan = body;
    bool saw_audio = false;
    while ((scan = strstr(scan, "m=audio ")) != NULL) {
        saw_audio = true;
        const char *m_line = scan;
        const char *eol = strpbrk(m_line, "\r\n");
        scan = eol ? (eol + 1) : (m_line + strlen(m_line));

        int cand_port = atoi(m_line + 8);
        if (cand_port <= 0 || cand_port > 65535) continue;

        /* Reject SRTP (RTP/SAVP); accept RTP/AVP and RTP/AVPF */
        const char *avp = strstr(m_line, "RTP/AVP");
        if (!avp || (eol && avp >= eol)) continue;

        const char *p = avp + 7;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;

        int first_pt = -1;
        bool has_g722 = false;
        while (*p && *p != '\r' && *p != '\n') {
            while (*p == ' ' || *p == '\t') p++;
            if (!isdigit((unsigned char)*p)) {
                while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
                continue;
            }
            int pt_num = atoi(p);
            if (pt_num == 9) has_g722 = true;
            if (first_pt < 0 && (pt_num == 9 || pt_num == 0 || pt_num == 8))
                first_pt = pt_num;
            while (isdigit((unsigned char)*p)) p++;
        }
        if (has_g722) first_pt = 9; /* Prefer 16 kHz wideband G.722 whenever offered by SIP peer */
        if (first_pt >= 0) {
            rport = cand_port;
            chosen_pt = first_pt;
            break;
        }
    }

    if (rport <= 0 || rport > 65535 || chosen_pt < 0)
        return !saw_audio;

    g_rtp_pt = chosen_pt;
    g_rtp_marker_next = true;
    rtp_rx_reset();

    /* Use symmetric source IP from SIP peer if SDP had RFC1918/NAT mismatch, else SDP c= */
    if (fallback_peer && fplen > 0) {
        g_rtp_peer_addr = *fallback_peer;
        g_rtp_peer_alen = fplen;
        if (g_rtp_peer_addr.ss_family == AF_INET6)
            ((struct sockaddr_in6 *)&g_rtp_peer_addr)->sin6_port = htons((uint16_t)rport);
        else if (g_rtp_peer_addr.ss_family == AF_INET)
            ((struct sockaddr_in *)&g_rtp_peer_addr)->sin_port = htons((uint16_t)rport);
        return true;
    }

    if (cip[0] != '\0') {
        memset(&g_rtp_peer_addr, 0, sizeof(g_rtp_peer_addr));
        if (is_ip6) {
            struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&g_rtp_peer_addr;
            s6->sin6_family = AF_INET6;
            s6->sin6_port = htons((uint16_t)rport);
            if (inet_pton(AF_INET6, cip, &s6->sin6_addr) == 1)
                g_rtp_peer_alen = sizeof(*s6);
        } else {
            struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&g_rtp_peer_addr;
            s6->sin6_family = AF_INET6;
            s6->sin6_port = htons((uint16_t)rport);
            char mapped[80];
            snprintf(mapped, sizeof(mapped), "::ffff:%s", cip);
            if (inet_pton(AF_INET6, mapped, &s6->sin6_addr) == 1)
                g_rtp_peer_alen = sizeof(*s6);
        }
    }
    return true;
}

static void sip_send_raw(const struct sockaddr_storage *dst, socklen_t dlen, const char *pkt) {
    if (g_sip_fd < 0 || !dst || dlen == 0 || !pkt) return;
    sendto(g_sip_fd, pkt, strlen(pkt), MSG_DONTWAIT, (const struct sockaddr *)dst, dlen);
}

/* RFC 3261 13.3.1.4: a provisional response stops INVITE retransmissions,
 * so a lost final response needs its own timer. Do not operate the modem. */
static void sip_retry_ok_locked(uint64_t now) {
    if (!g_invite_ok.next) return;
    if (g_sip_dlg != SIP_DLG_ACTIVE || now >= g_invite_ok.expires) {
        g_invite_ok.next = 0;
        return;
    }
    if (now < g_invite_ok.next) return;
    sip_send_raw(&g_sip_dlg_addr, g_sip_dlg_alen, g_invite_ok.reply);
    if (g_invite_ok.delay_ms < 4000) g_invite_ok.delay_ms *= 2;
    g_invite_ok.next = now + g_invite_ok.delay_ms;
}

static void sip_send_response_locked(const struct sockaddr_storage *dst, socklen_t dlen,
                                     int code, const char *reason,
                                     const char *via, const char *from, const char *to,
                                     const char *callid, const char *cseq,
                                     const char *extra_hdrs, const char *sdp_body) {
    char lip[64];
    bool v6 = false;
    discover_local_ip_for_peer(dst, dlen, lip, sizeof(lip), &v6);
    char host_br[72];
    if (v6) snprintf(host_br, sizeof(host_br), "[%s]", lip);
    else    snprintf(host_br, sizeof(host_br), "%s", lip);

    size_t blen = sdp_body ? strlen(sdp_body) : 0;
    char pkt[2048];
    snprintf(pkt, sizeof(pkt),
        "SIP/2.0 %d %s\r\n"
        "Via: %s\r\n"
        "From: %s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %s\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "User-Agent: Mwrt-U60Pro/25.12\r\n"
        "%s"
        "%s"
        "Content-Length: %zu\r\n\r\n"
        "%s",
        code, reason,
        via, from, to, callid, cseq,
        g_cfg.sip_user, host_br, g_cfg.sip_port,
        extra_hdrs ? extra_hdrs : "",
        blen ? "Content-Type: application/sdp\r\n" : "",
        blen,
        sdp_body ? sdp_body : "");
    uint32_t seq;
    if (code == 200 && sdp_body && sip_cseq(cseq, "INVITE", &seq)) {
        uint64_t now = mono_ms();
        g_invite_ok.seq = seq;
        snprintf(g_invite_ok.reply, sizeof(g_invite_ok.reply), "%s", pkt);
        snprintf(g_invite_ok.via, sizeof(g_invite_ok.via), "%s", via);
        snprintf(g_invite_ok.from, sizeof(g_invite_ok.from), "%s", from);
        snprintf(g_invite_ok.to, sizeof(g_invite_ok.to), "%s", to);
        g_invite_ok.delay_ms = 500;
        g_invite_ok.next = now + 500;
        g_invite_ok.expires = now + 32000;
    }
    sip_send_raw(dst, dlen, pkt);
}

static void sip_on_modem_state_change_locked(uint8_t prev_qmi, uint8_t new_qmi) {
    if (g_sip_fd < 0 || !g_cfg.sip_enabled) return;
    time_t now = time(NULL);

    /* 1. Outbound call initiated from SIP phone (UAS leg) */
    if (g_sip_dlg == SIP_DLG_UAS_RINGING) {
        if (new_qmi == QMI_CALL_STATE_ALERTING && prev_qmi != QMI_CALL_STATE_ALERTING) {
            char sdp[512];
            build_local_sdp_locked(&g_sip_dlg_addr, g_sip_dlg_alen, sdp, sizeof(sdp));
            sip_send_response_locked(&g_sip_dlg_addr, g_sip_dlg_alen, 183, "Session Progress",
                                     g_sip_via_hdr, g_sip_from_hdr, g_sip_to_hdr,
                                     g_sip_callid, g_sip_cseq_hdr, NULL, sdp);
        } else if (new_qmi == QMI_CALL_STATE_CONVERSATION) {
            char sdp[512];
            build_local_sdp_locked(&g_sip_dlg_addr, g_sip_dlg_alen, sdp, sizeof(sdp));
            sip_send_response_locked(&g_sip_dlg_addr, g_sip_dlg_alen, 200, "OK",
                                     g_sip_via_hdr, g_sip_from_hdr, g_sip_to_hdr,
                                     g_sip_callid, g_sip_cseq_hdr, NULL, sdp);
            g_sip_dlg = SIP_DLG_ACTIVE;
        } else if (new_qmi == QMI_CALL_STATE_END) {
            sip_send_response_locked(&g_sip_dlg_addr, g_sip_dlg_alen, 486, "Busy Here",
                                     g_sip_via_hdr, g_sip_from_hdr, g_sip_to_hdr,
                                     g_sip_callid, g_sip_cseq_hdr, NULL, NULL);
            g_sip_dlg = SIP_DLG_NONE;
            rtp_rx_reset();
            g_rtp_peer_alen = 0;
        }
        return;
    }

    /* 2. Inbound cellular call -> send SIP INVITE to registered softphone (UAC leg) */
    if (g_sip_dlg == SIP_DLG_NONE &&
        (new_qmi == QMI_CALL_STATE_INCOMING || new_qmi == QMI_CALL_STATE_SETUP) &&
        g_sip_reg_exp > now && g_sip_reg_alen > 0) {
        char lip[64], rip[64];
        bool v6 = false;
        uint16_t rport = 5060;
        discover_local_ip_for_peer(&g_sip_reg_addr, g_sip_reg_alen, lip, sizeof(lip), &v6);
        format_sockaddr_ip_port(&g_sip_reg_addr, rip, sizeof(rip), &rport);
        char lhost[72], rhost[72];
        snprintf(lhost, sizeof(lhost), v6 ? "[%s]" : "%s", lip);
        snprintf(rhost, sizeof(rhost), strchr(rip, ':') ? "[%s]" : "%s", rip);

        sip_reset_invites();
        char cid_rand[24];
        gen_random_alnum(cid_rand, 20);
        snprintf(g_sip_callid, sizeof(g_sip_callid), "%s@%s", cid_rand, lhost);
        gen_random_alnum(g_sip_local_tag, 12);
        g_sip_cseq_num++;
        g_sip_dlg_addr = g_sip_reg_addr;
        g_sip_dlg_alen = g_sip_reg_alen;
        snprintf(g_sip_remote_uri, sizeof(g_sip_remote_uri), "sip:%s@%s:%u", g_cfg.sip_user, rhost, rport);

        const char *caller = g_remote_num[0] ? g_remote_num : "unknown";
        snprintf(g_sip_from_hdr, sizeof(g_sip_from_hdr), "\"%s\" <sip:%s@%s>;tag=%s", caller, caller, lhost, g_sip_local_tag);
        snprintf(g_sip_to_hdr, sizeof(g_sip_to_hdr), "<%s>", g_sip_remote_uri);

        char sdp[512], pkt[2048], branch[24];
        gen_random_alnum(branch, 14);
        snprintf(g_local_invite_via, sizeof(g_local_invite_via),
                 "SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport", lhost, g_cfg.sip_port, branch);
        g_rtp_pt = 9;
        g_rtp_marker_next = true;
        rtp_rx_reset();
        build_local_sdp_locked(&g_sip_dlg_addr, g_sip_dlg_alen, sdp, sizeof(sdp));
        snprintf(pkt, sizeof(pkt),
            "INVITE %s SIP/2.0\r\n"
            "Via: %s\r\n"
            "Max-Forwards: 70\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %u INVITE\r\n"
            "Contact: <sip:%s@%s:%d>\r\n"
            "Content-Type: application/sdp\r\n"
            "Content-Length: %zu\r\n\r\n"
            "%s",
            g_sip_remote_uri, g_local_invite_via,
            g_sip_from_hdr, g_sip_to_hdr,
            g_sip_callid,
            g_sip_cseq_num,
            caller, lhost, g_cfg.sip_port,
            strlen(sdp), sdp);
        sip_send_raw(&g_sip_dlg_addr, g_sip_dlg_alen, pkt);
        g_sip_dlg = SIP_DLG_UAC_RINGING;
        return;
    }

    /* 3. Cellular call ended or answered elsewhere while SIP UAC/ACTIVE leg exists */
    if (new_qmi == QMI_CALL_STATE_END && (g_sip_dlg == SIP_DLG_UAC_RINGING || g_sip_dlg == SIP_DLG_ACTIVE)) {
        char lip[64];
        bool v6 = false;
        discover_local_ip_for_peer(&g_sip_dlg_addr, g_sip_dlg_alen, lip, sizeof(lip), &v6);
        char lhost[72], branch[24], pkt[1536];
        snprintf(lhost, sizeof(lhost), v6 ? "[%s]" : "%s", lip);
        gen_random_alnum(branch, 14);

        bool cancel = g_sip_dlg == SIP_DLG_UAC_RINGING;
        bool local_origin = g_local_invite_via[0] != 0;
        const char *m = cancel ? "CANCEL" : "BYE";
        char bye_via[160];
        snprintf(bye_via, sizeof(bye_via), "SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport",
                 lhost, g_cfg.sip_port, branch);
        uint32_t cs = cancel ? g_sip_cseq_num : (++g_sip_cseq_num);
        snprintf(pkt, sizeof(pkt),
            "%s %s SIP/2.0\r\n"
            "Via: %s\r\n"
            "Max-Forwards: 70\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %u %s\r\n"
            "Content-Length: 0\r\n\r\n",
            m, g_sip_remote_uri[0] ? g_sip_remote_uri : "sip:client@lan",
            cancel ? g_local_invite_via : bye_via,
            local_origin ? g_sip_from_hdr : g_sip_to_hdr,
            local_origin ? g_sip_to_hdr : g_sip_from_hdr,
            g_sip_callid,
            cs, m);
        sip_send_raw(&g_sip_dlg_addr, g_sip_dlg_alen, pkt);
        g_sip_dlg = SIP_DLG_NONE;
        rtp_rx_reset();
        g_rtp_peer_alen = 0;
    }
}

/* RFC 3581: fill a requested valueless rport on the top Via. A branch
 * containing the word "rport" is not a request for symmetric signalling. */
static void sip_response_via(char *out, size_t cap, const char *raw,
                             const char *ip, uint16_t port) {
    const char *end = raw + strcspn(raw, ",");
    const char *rport = NULL, *received = NULL;
    for (const char *p = raw; p < end; ++p) {
        if (*p != ';') continue;
        const char *key = p + 1;
        key += strspn(key, " \t");
        size_t n = strcspn(key, "=;, \t");
        const char *next = key + n;
        next += strspn(next, " \t");
        if (n == 5 && !strncasecmp(key, "rport", n) && (next == end || *next == ';'))
            rport = key + n;
        if (n == 8 && !strncasecmp(key, "received", n) && *next == '=')
            received = key;
    }
    const char *insert = rport ? rport : end;
    char suffix[8] = "";
    if (rport) snprintf(suffix, sizeof(suffix), "=%u", port);
    snprintf(out, cap, "%.*s%s%.*s%s%s%s", (int)(insert - raw), raw, suffix,
             (int)(end - insert), insert, received ? "" : ";received=", received ? "" : ip, end);
}

static void sip_on_readable(void) {
    char buf[4096];
    struct sockaddr_storage from;
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(g_sip_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
    if (n <= 10) return;
    buf[n] = '\0';

    pthread_mutex_lock(&g_lock);
    char via_raw[200], from_h[160], to_h[160], callid[128], cseq[64];
    sip_get_hdr(buf, "Via", "v", via_raw, sizeof(via_raw));
    sip_get_hdr(buf, "From", "f", from_h, sizeof(from_h));
    sip_get_hdr(buf, "To", "t", to_h, sizeof(to_h));
    sip_get_hdr(buf, "Call-ID", "i", callid, sizeof(callid));
    sip_get_hdr(buf, "CSeq", NULL, cseq, sizeof(cseq));

    /* Append received & rport to Via for NAT/VPN compatibility */
    char peer_ip[64];
    uint16_t peer_port = 0;
    format_sockaddr_ip_port(&from, peer_ip, sizeof(peer_ip), &peer_port);
    char via[320];
    sip_response_via(via, sizeof(via), via_raw, peer_ip, peer_port);

    const char *body = strstr(buf, "\r\n\r\n");
    if (body) body += 4;

    /* Handle SIP Responses (for UAC leg: incoming cellular call ringing SIP phone) */
    if (strncmp(buf, "SIP/2.0 ", 8) == 0) {
        int code = atoi(buf + 8);
        uint32_t seq;
        if (g_local_invite_via[0] && g_sip_callid[0] && !strcmp(callid, g_sip_callid) &&
            sockaddr_same_ip(&from, &g_sip_dlg_addr) && sip_same_via(via_raw, g_local_invite_via) &&
            sip_cseq(cseq, "INVITE", &seq) && seq == g_sip_cseq_num) {
            if (g_invite_ack[0] && code == g_ack_code && mono_ms() < g_ack_expires &&
                sip_same_param(to_h, g_sip_to_hdr, ";tag=")) {
                /* Lost ACK. Never reapply SDP or answer/reject the modem twice. */
                sip_send_raw(&from, flen, g_invite_ack);
            } else if (g_sip_dlg == SIP_DLG_UAC_RINGING && code >= 200 && code < 700) {
                if (to_h[0]) snprintf(g_sip_to_hdr, sizeof(g_sip_to_hdr), "%s", to_h);
                /* A non-2xx ACK belongs to the INVITE transaction. A 2xx ACK
                 * starts a separate transaction with a fresh Via branch. */
                char ack_via[160];
                if (code < 300) {
                    char lip[64], lhost[72], branch[24];
                    bool v6 = false;
                    discover_local_ip_for_peer(&from, flen, lip, sizeof(lip), &v6);
                    snprintf(lhost, sizeof(lhost), v6 ? "[%s]" : "%s", lip);
                    gen_random_alnum(branch, 14);
                    snprintf(ack_via, sizeof(ack_via), "SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport",
                             lhost, g_cfg.sip_port, branch);
                } else {
                    snprintf(ack_via, sizeof(ack_via), "%s", g_local_invite_via);
                }
                snprintf(g_invite_ack, sizeof(g_invite_ack),
                    "ACK %s SIP/2.0\r\n"
                    "Via: %s\r\n"
                    "Max-Forwards: 70\r\n"
                    "From: %s\r\n"
                    "To: %s\r\n"
                    "Call-ID: %s\r\n"
                    "CSeq: %u ACK\r\n"
                    "Content-Length: 0\r\n\r\n",
                    g_sip_remote_uri, ack_via, g_sip_from_hdr, g_sip_to_hdr, callid, seq);
                g_ack_code = code;
                g_ack_expires = mono_ms() + 32000;
                sip_send_raw(&from, flen, g_invite_ack);
                char dummy_err[64];
                if (code < 300) {
                    parse_remote_sdp_locked(body, &from, flen);
                    g_sip_dlg = SIP_DLG_ACTIVE;
                    modem_answer_locked(dummy_err, sizeof(dummy_err));
                } else {
                    g_sip_dlg = SIP_DLG_NONE;
                    rtp_rx_reset();
                    g_rtp_peer_alen = 0;
                    if (code == 486 || code == 603)
                        modem_hangup_locked(dummy_err, sizeof(dummy_err));
                }
            }
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    /* Handle SIP Requests */
    if (strncmp(buf, "ACK ", 4) == 0) {
        uint32_t seq;
        if (g_sip_dlg == SIP_DLG_ACTIVE && g_invite_ok.next &&
            !strcmp(callid, g_sip_callid) && sockaddr_same_ip(&from, &g_sip_dlg_addr) &&
            sip_cseq(cseq, "ACK", &seq) && seq == g_invite_ok.seq &&
            sip_same_param(from_h, g_invite_ok.from, ";tag=") &&
            sip_same_param(to_h, g_invite_ok.to, ";tag="))
            g_invite_ok.next = 0;
    } else if (strncmp(buf, "REGISTER ", 9) == 0) {
        if (!sip_check_auth_locked(buf, "REGISTER")) {
            char chal[256], to_tag[200];
            snprintf(chal, sizeof(chal),
                     "WWW-Authenticate: Digest realm=\"u60.lan\", nonce=\"%s\", algorithm=MD5, qop=\"auth\"\r\n",
                     g_sip_nonce);
            snprintf(to_tag, sizeof(to_tag), "%s;tag=u60reg", to_h);
            sip_send_response_locked(&from, flen, 401, "Unauthorized", via, from_h, to_tag, callid, cseq, chal, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        char exp_h[32], contact_h[160];
        int exp = 3600;
        if (sip_get_hdr(buf, "Expires", NULL, exp_h, sizeof(exp_h))) exp = atoi(exp_h);
        if (sip_get_hdr(buf, "Contact", "m", contact_h, sizeof(contact_h))) {
            const char *ep = strcasestr(contact_h, "expires=");
            if (ep) exp = atoi(ep + 8);
        }
        if (exp <= 0) {
            g_sip_reg_exp = 0;
            g_sip_reg_alen = 0;
            g_sip_reg_peer[0] = '\0';
        } else {
            if (exp > 7200) exp = 7200;
            g_sip_reg_addr = from;
            g_sip_reg_alen = flen;
            g_sip_reg_exp = time(NULL) + exp;
            snprintf(g_sip_reg_peer, sizeof(g_sip_reg_peer), "%s:%u", peer_ip, peer_port);
        }
        char extra[64], to_tag[200];
        snprintf(extra, sizeof(extra), "Expires: %d\r\n", exp > 0 ? exp : 0);
        snprintf(to_tag, sizeof(to_tag), "%s;tag=u60reg", to_h);
        sip_send_response_locked(&from, flen, 200, "OK", via, from_h, to_tag, callid, cseq, extra, NULL);
        publish_state_locked(true);
    } else if (strncmp(buf, "OPTIONS ", 8) == 0 || strncmp(buf, "SUBSCRIBE ", 10) == 0 || strncmp(buf, "NOTIFY ", 7) == 0) {
        char to_tag[200];
        if (strcasestr(to_h, ";tag=")) snprintf(to_tag, sizeof(to_tag), "%s", to_h);
        else snprintf(to_tag, sizeof(to_tag), "%s;tag=u60opt", to_h);
        sip_send_response_locked(&from, flen, 200, "OK", via, from_h, to_tag, callid, cseq,
                                 "Allow: INVITE, ACK, CANCEL, OPTIONS, BYE, REGISTER, INFO\r\n", NULL);
    } else if (strncmp(buf, "INVITE ", 7) == 0) {
        if (!sip_check_auth_locked(buf, "INVITE")) {
            char chal[256], to_tag[200];
            snprintf(chal, sizeof(chal),
                     "WWW-Authenticate: Digest realm=\"u60.lan\", nonce=\"%s\", algorithm=MD5, qop=\"auth\"\r\n",
                     g_sip_nonce);
            snprintf(to_tag, sizeof(to_tag), "%s;tag=u60auth", to_h);
            sip_send_response_locked(&from, flen, 401, "Unauthorized", via, from_h, to_tag, callid, cseq, chal, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        uint32_t seq;
        if (!sip_cseq(cseq, "INVITE", &seq)) {
            sip_send_response_locked(&from, flen, 400, "Bad Request", via, from_h, to_h, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        /* Handle INVITE retransmission / in-dialog re-INVITE / concurrent call before mutating RTP state or dialing */
        if (g_sip_dlg != SIP_DLG_NONE && g_sip_callid[0] != '\0' &&
            strcmp(callid, g_sip_callid) == 0 && sockaddr_same_ip(&from, &g_sip_dlg_addr)) {
            if (g_sip_dlg == SIP_DLG_ACTIVE && g_invite_ok.reply[0] && seq <= g_invite_ok.seq) {
                /* Replay the original transaction, not the SDP side effects. */
                if (seq == g_invite_ok.seq && sip_same_via(via_raw, g_invite_ok.via))
                    sip_send_raw(&from, flen, g_invite_ok.reply);
                else
                    sip_send_response_locked(&from, flen, 500, "Stale INVITE", via, from_h, to_h, callid, cseq, NULL, NULL);
                pthread_mutex_unlock(&g_lock);
                return;
            }
            char to_resp[320];
            if (strcasestr(to_h, ";tag="))
                snprintf(to_resp, sizeof(to_resp), "%s", to_h);
            else if (g_sip_to_hdr[0] != '\0')
                snprintf(to_resp, sizeof(to_resp), "%s", g_sip_to_hdr);
            else
                snprintf(to_resp, sizeof(to_resp), "%s;tag=%s", to_h, g_sip_local_tag);

            if (g_qmi_state == QMI_CALL_STATE_CONVERSATION) {
                if (body && body[0] && !parse_remote_sdp_locked(body, &from, flen)) {
                    sip_send_response_locked(&from, flen, 488, "Not Acceptable Here", via, from_h, to_resp, callid, cseq, NULL, NULL);
                    pthread_mutex_unlock(&g_lock);
                    return;
                }
                g_sip_dlg = SIP_DLG_ACTIVE;
                g_sip_dlg_addr = from;
                g_sip_dlg_alen = flen;
                char sdp[512];
                build_local_sdp_locked(&from, flen, sdp, sizeof(sdp));
                sip_send_response_locked(&from, flen, 200, "OK", via, from_h, to_resp, callid, cseq, NULL, sdp);
            } else {
                sip_send_response_locked(&from, flen, 100, "Trying", via, from_h, to_resp, callid, cseq, NULL, NULL);
                if (g_qmi_state == QMI_CALL_STATE_ALERTING)
                    sip_send_response_locked(&from, flen, 180, "Ringing", via, from_h, to_resp, callid, cseq, NULL, NULL);
            }
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if ((g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) || g_sip_dlg != SIP_DLG_NONE) {
            char busy_tag[16], busy_to[200];
            gen_random_alnum(busy_tag, 12);
            if (strcasestr(to_h, ";tag="))
                snprintf(busy_to, sizeof(busy_to), "%s", to_h);
            else
                snprintf(busy_to, sizeof(busy_to), "%s;tag=%s", to_h, busy_tag);
            sip_send_response_locked(&from, flen, 486, "Busy Here", via, from_h, busy_to, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        /* Extract target phone number from Request-URI: INVITE sip:10086@... */
        const char *u = strstr(buf + 7, "sip:");
        char target[40] = "";
        if (u) {
            u += 4;
            size_t k = 0;
            while (*u && *u != '@' && *u != ' ' && *u != ';' && k + 1 < sizeof(target))
                target[k++] = *u++;
            target[k] = '\0';
        }
        gen_random_alnum(g_sip_local_tag, 12);
        char to_with_tag[200];
        if (strcasestr(to_h, ";tag=")) snprintf(to_with_tag, sizeof(to_with_tag), "%s", to_h);
        else snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s", to_h, g_sip_local_tag);

        if (body && body[0] && !parse_remote_sdp_locked(body, &from, flen)) {
            sip_send_response_locked(&from, flen, 488, "Not Acceptable Here", via, from_h, to_with_tag, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        sip_send_response_locked(&from, flen, 100, "Trying", via, from_h, to_with_tag, callid, cseq, NULL, NULL);

        char err[96];
        if (!modem_dial_locked(target, err, sizeof(err))) {
            g_rtp_peer_alen = 0;
            sip_send_response_locked(&from, flen, 503, "Service Unavailable", via, from_h, to_with_tag, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        sip_reset_invites();
        g_sip_dlg = SIP_DLG_UAS_RINGING;
        g_sip_dlg_addr = from;
        g_sip_dlg_alen = flen;
        snprintf(g_sip_via_hdr, sizeof(g_sip_via_hdr), "%s", via);
        snprintf(g_sip_from_hdr, sizeof(g_sip_from_hdr), "%s", from_h);
        snprintf(g_sip_to_hdr, sizeof(g_sip_to_hdr), "%s", to_with_tag);
        snprintf(g_sip_callid, sizeof(g_sip_callid), "%s", callid);
        snprintf(g_sip_cseq_hdr, sizeof(g_sip_cseq_hdr), "%s", cseq);
        snprintf(g_sip_remote_uri, sizeof(g_sip_remote_uri),
                 strchr(peer_ip, ':') ? "sip:client@[%s]:%u" : "sip:client@%s:%u",
                 peer_ip, peer_port);
    } else if (strncmp(buf, "CANCEL ", 7) == 0 || strncmp(buf, "BYE ", 4) == 0) {
        bool is_cancel = (strncmp(buf, "CANCEL ", 7) == 0);
        bool pending = g_sip_dlg == SIP_DLG_UAS_RINGING;
        uint32_t seq, original;
        bool match_cancel = !is_cancel ||
            (sip_cseq(cseq, "CANCEL", &seq) &&
             (pending ? (sip_cseq(g_sip_cseq_hdr, "INVITE", &original) && seq == original &&
                         sip_same_via(via_raw, g_sip_via_hdr))
                      : (g_invite_ok.reply[0] && seq == g_invite_ok.seq &&
                         sip_same_via(via_raw, g_invite_ok.via))));
        if (!match_cancel || g_sip_dlg == SIP_DLG_NONE || g_sip_callid[0] == '\0' ||
            strcmp(callid, g_sip_callid) != 0 || !sockaddr_same_ip(&from, &g_sip_dlg_addr)) {
            sip_send_response_locked(&from, flen, 481, "Call/Transaction Does Not Exist", via, from_h, to_h, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        sip_send_response_locked(&from, flen, 200, "OK", via, from_h, to_h, callid, cseq, NULL, NULL);
        if (is_cancel && !pending) {
            /* RFC 3261 9.2: a CANCEL after the final response has no effect. */
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if (is_cancel) {
            sip_send_response_locked(&from, flen, 487, "Request Terminated",
                                     g_sip_via_hdr, g_sip_from_hdr, g_sip_to_hdr, g_sip_callid, g_sip_cseq_hdr, NULL, NULL);
        }
        g_sip_dlg = SIP_DLG_NONE;
        rtp_rx_reset();
        g_rtp_peer_alen = 0;
        char err[64];
        modem_hangup_locked(err, sizeof(err));
    } else if (strncmp(buf, "INFO ", 5) == 0) {
        if (g_sip_dlg == SIP_DLG_NONE || g_sip_callid[0] == '\0' ||
            strcmp(callid, g_sip_callid) != 0 || !sockaddr_same_ip(&from, &g_sip_dlg_addr)) {
            sip_send_response_locked(&from, flen, 481, "Call/Transaction Does Not Exist", via, from_h, to_h, callid, cseq, NULL, NULL);
            pthread_mutex_unlock(&g_lock);
            return;
        }
        /* SIP INFO DTMF: Signal=1 or raw single digit */
        if (body) {
            const char *sig = strcasestr(body, "Signal=");
            char d = 0;
            if (sig) {
                sig += 7;
                while (*sig == ' ') sig++;
                d = *sig;
            } else if (isdigit((unsigned char)body[0]) || body[0] == '*' || body[0] == '#') {
                d = body[0];
            }
            if (d) modem_send_dtmf_locked(d);
        }
        sip_send_response_locked(&from, flen, 200, "OK", via, from_h, to_h, callid, cseq, NULL, NULL);
    }
    pthread_mutex_unlock(&g_lock);
}

static void rtp_on_readable(void) {
    for (int iter = 0; iter < 16; iter++) {
        uint8_t pkt[1500];
        struct sockaddr_storage from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(g_rtp_fd, pkt, sizeof(pkt), MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
        if (n < 0) break;
        if (n < 12) continue;
        if ((pkt[0] >> 6) != 2) continue;

        int cc = pkt[0] & 0x0F;
        bool ext = (pkt[0] & 0x10) != 0;
        size_t hdr_len = 12 + (size_t)cc * 4;
        if (ext) {
            if (hdr_len + 4 > (size_t)n) continue;
            uint16_t elen = ((uint16_t)pkt[hdr_len + 2] << 8) | pkt[hdr_len + 3];
            hdr_len += 4 + (size_t)elen * 4;
        }
        if (hdr_len >= (size_t)n) continue;

        uint8_t pt = pkt[1] & 0x7F;
        uint32_t ts = ((uint32_t)pkt[4]<<24) | ((uint32_t)pkt[5]<<16) | ((uint32_t)pkt[6]<<8) | pkt[7];
        const uint8_t *payload = pkt + hdr_len;
        size_t plen = (size_t)n - hdr_len;

        if (pkt[0] & 0x20) {
            size_t pad = pkt[n - 1];
            if (!pad || pad >= plen) continue;
            plen -= pad;
        }
        if (pt != 9 && pt != 0 && pt != 8 && !(pt == 101 && plen >= 4)) continue;

        /* Authenticate RTP source IP against the active SIP dialog before accepting peer port or audio */
        pthread_mutex_lock(&g_lock);
        if (g_sip_dlg == SIP_DLG_NONE || !sockaddr_same_ip(&from, &g_sip_dlg_addr)) {
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        g_rtp_peer_addr = from;
        g_rtp_peer_alen = flen;
        if (pt == 101 && plen >= 4) {
            /* RFC 2833 / 4733 telephone-event */
            if (ts != g_last_rfc2833_ts) {
                g_last_rfc2833_ts = ts;
                static const char ev_map[16] = "0123456789*#ABCD";
                uint8_t ev = payload[0];
                if (ev < 16) modem_send_dtmf_locked(ev_map[ev]);
            }
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        uint32_t ssrc = ((uint32_t)pkt[8]<<24) | ((uint32_t)pkt[9]<<16) |
                        ((uint32_t)pkt[10]<<8) | pkt[11];
        rtp_rx_push(ssrc, ts, pt, payload, plen);
        pthread_mutex_unlock(&g_lock);
    }
}

/* -------------------- TLS / HTTPS Reverse Proxy (:443) + Native WSS/WS (/ws-voice) -------------------- */
static bool tls_init(void) {
    if (g_tls.ready) return true;
    system(VOICE_ENV_SH " ensure-cert >/dev/null 2>&1");

    g_tls.dl_crypto = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_tls.dl_crypto) g_tls.dl_crypto = dlopen("/usr/lib/libcrypto.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_tls.dl_crypto) g_tls.dl_crypto = dlopen("/proc/1/root/usr/lib/libcrypto.so.3", RTLD_NOW | RTLD_GLOBAL);

    g_tls.dl_ssl = dlopen("libssl.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_tls.dl_ssl) g_tls.dl_ssl = dlopen("/usr/lib/libssl.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_tls.dl_ssl) g_tls.dl_ssl = dlopen("/proc/1/root/usr/lib/libssl.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!g_tls.dl_ssl) return false;

    g_tls.fn_method   = (TLS_server_method_fn)dlsym(g_tls.dl_ssl, "TLS_server_method");
    g_tls.fn_ctx_new  = (SSL_CTX_new_fn)dlsym(g_tls.dl_ssl, "SSL_CTX_new");
    g_tls.fn_ctx_free = (SSL_CTX_free_fn)dlsym(g_tls.dl_ssl, "SSL_CTX_free");
    g_tls.fn_use_cert = (SSL_CTX_use_certificate_file_fn)dlsym(g_tls.dl_ssl, "SSL_CTX_use_certificate_file");
    g_tls.fn_use_key  = (SSL_CTX_use_PrivateKey_file_fn)dlsym(g_tls.dl_ssl, "SSL_CTX_use_PrivateKey_file");
    g_tls.fn_new      = (SSL_new_fn)dlsym(g_tls.dl_ssl, "SSL_new");
    g_tls.fn_free     = (SSL_free_fn)dlsym(g_tls.dl_ssl, "SSL_free");
    g_tls.fn_set_fd   = (SSL_set_fd_fn)dlsym(g_tls.dl_ssl, "SSL_set_fd");
    g_tls.fn_accept   = (SSL_accept_fn)dlsym(g_tls.dl_ssl, "SSL_accept");
    g_tls.fn_read     = (SSL_read_fn)dlsym(g_tls.dl_ssl, "SSL_read");
    g_tls.fn_write    = (SSL_write_fn)dlsym(g_tls.dl_ssl, "SSL_write");
    g_tls.fn_pending  = (SSL_pending_fn)dlsym(g_tls.dl_ssl, "SSL_pending");
    g_tls.fn_shutdown = (SSL_shutdown_fn)dlsym(g_tls.dl_ssl, "SSL_shutdown");

    if (!g_tls.fn_method || !g_tls.fn_ctx_new || !g_tls.fn_use_cert || !g_tls.fn_use_key ||
        !g_tls.fn_new || !g_tls.fn_set_fd || !g_tls.fn_accept || !g_tls.fn_read || !g_tls.fn_write)
        return false;

    g_tls.ctx = g_tls.fn_ctx_new(g_tls.fn_method());
    if (!g_tls.ctx) return false;
    /* SSL_FILETYPE_PEM == 1 */
    if (g_tls.fn_use_cert(g_tls.ctx, TLS_CERT_PATH, 1) != 1 ||
        g_tls.fn_use_key(g_tls.ctx, TLS_KEY_PATH, 1) != 1) {
        g_tls.fn_ctx_free(g_tls.ctx);
        g_tls.ctx = NULL;
        return false;
    }
    g_tls.ready = true;
    return true;
}

static ssize_t io_read(int fd, SSL *ssl, void *buf, size_t len) {
    if (ssl) return g_tls.fn_read(ssl, buf, (int)len);
    return recv(fd, buf, len, 0);
}

static bool io_write_all(int fd, SSL *ssl, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t nw = ssl ? (ssize_t)g_tls.fn_write(ssl, p, (int)rem)
                         : send(fd, p, rem, MSG_NOSIGNAL);
        if (nw <= 0) {
            if (!ssl && errno == EINTR) continue;
            return false;
        }
        p += nw;
        rem -= (size_t)nw;
    }
    return true;
}

static bool io_read_exact(int fd, SSL *ssl, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t nr = io_read(fd, ssl, p, rem);
        if (nr <= 0) {
            if (!ssl && errno == EINTR) continue;
            return false;
        }
        p += nr;
        rem -= (size_t)nr;
    }
    return true;
}

static bool ws_write_frame_direct(int fd, SSL *ssl, uint8_t opcode, const void *payload, size_t len) {
    uint8_t hdr[10];
    size_t hlen = 0;
    hdr[0] = 0x80 | (opcode & 0x0F);
    if (len < 126) {
        hdr[1] = (uint8_t)len;
        hlen = 2;
    } else if (len <= 65535) {
        hdr[1] = 126;
        hdr[2] = (uint8_t)(len >> 8);
        hdr[3] = (uint8_t)(len & 0xFF);
        hlen = 4;
    } else {
        return false;
    }
    return io_write_all(fd, ssl, hdr, hlen) &&
           (len == 0 || io_write_all(fd, ssl, payload, len));
}

static void ws_enqueue_frame(WsClient *c, uint8_t opcode, const void *payload, size_t len) {
    if (len > 65535) return;
    pthread_mutex_lock(&c->qlock);
    if (!c->used) {
        pthread_mutex_unlock(&c->qlock);
        return;
    }
    if (c->q_cnt >= WS_OUT_Q_CAP) {
        /* Drop oldest queued frame on slow clients so DSP RX / state broadcasts never stall */
        WsOutFrame *old = &c->q[c->q_r];
        if (old->heap_buf) {
            free(old->heap_buf);
            old->heap_buf = NULL;
        }
        c->q_r = (c->q_r + 1) % WS_OUT_Q_CAP;
        c->q_cnt--;
    }
    uint8_t *hb = NULL;
    if (len > WS_INLINE_BYTES) {
        hb = malloc(len);
        if (!hb) {
            pthread_mutex_unlock(&c->qlock);
            return;
        }
        memcpy(hb, payload, len);
    }
    WsOutFrame *f = &c->q[c->q_w];
    f->opcode = opcode;
    f->len = (uint16_t)len;
    f->heap_buf = hb;
    if (!hb && len > 0 && payload)
        memcpy(f->inline_buf, payload, len);
    c->q_w = (c->q_w + 1) % WS_OUT_Q_CAP;
    c->q_cnt++;
    int wfd = c->wake_pipe[1];
    if (wfd >= 0) {
        ssize_t wr = write(wfd, "w", 1);
        (void)wr;
    }
    pthread_mutex_unlock(&c->qlock);
}

static bool ws_flush_outbound(WsClient *c, int fd, SSL *ssl) {
    for (;;) {
        uint8_t opcode = 0;
        uint16_t len = 0;
        uint8_t *hb = NULL;
        uint8_t ibuf[WS_INLINE_BYTES];

        pthread_mutex_lock(&c->qlock);
        if (c->q_cnt <= 0) {
            pthread_mutex_unlock(&c->qlock);
            return true;
        }
        WsOutFrame *f = &c->q[c->q_r];
        opcode = f->opcode;
        len = f->len;
        hb = f->heap_buf;
        f->heap_buf = NULL;
        if (!hb && len > 0)
            memcpy(ibuf, f->inline_buf, len);
        c->q_r = (c->q_r + 1) % WS_OUT_Q_CAP;
        c->q_cnt--;
        pthread_mutex_unlock(&c->qlock);

        bool ok = ws_write_frame_direct(fd, ssl, opcode, hb ? hb : ibuf, len);
        if (hb) free(hb);
        if (!ok) return false;
    }
}

static void ws_broadcast_json(const char *json_str) {
    size_t len = strlen(json_str);
    pthread_mutex_lock(&g_ws_list_lock);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (g_ws[i].used)
            ws_enqueue_frame(&g_ws[i], 0x1, json_str, len);
    }
    pthread_mutex_unlock(&g_ws_list_lock);
}

static void ws_broadcast_pcm(const uint8_t *pcm_bytes, size_t len) {
    pthread_mutex_lock(&g_ws_list_lock);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (g_ws[i].used)
            ws_enqueue_frame(&g_ws[i], 0x2, pcm_bytes, len);
    }
    pthread_mutex_unlock(&g_ws_list_lock);
}

static bool check_32hex_ubus_sid(const char *sid) {
    if (!sid) return false;
    for (int i = 0; i < 32; i++) {
        char c = sid[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    if (sid[32] != '\0') return false;

    char cmd[192];
    snprintf(cmd, sizeof(cmd), "/bin/ubus call session get '{\"ubus_rpc_session\":\"%s\"}' 2>/dev/null", sid);
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;
    char out[1024] = {0};
    size_t n = fread(out, 1, sizeof(out) - 1, fp);
    out[n] = '\0';
    pclose(fp);
    return (strstr(out, "\"username\"") != NULL || strstr(out, "\"token\"") != NULL);
}

static bool validate_ws_http_auth(const char *req_hdr) {
    const char *keys[4] = { "token=", "sysauth_u60=", "sysauth_http=", "sysauth_https=" };
    for (int k = 0; k < 4; k++) {
        const char *p = req_hdr;
        size_t klen = strlen(keys[k]);
        while ((p = strstr(p, keys[k])) != NULL) {
            p += klen;
            char sid[33];
            int i = 0;
            while (i < 32 && isxdigit((unsigned char)p[i])) {
                sid[i] = (char)tolower((unsigned char)p[i]);
                i++;
            }
            sid[i] = '\0';
            if (i == 32 && !isxdigit((unsigned char)p[32]) && check_32hex_ubus_sid(sid))
                return true;
        }
    }
    return false;
}

static void handle_json_rpc_command(const char *req_json, char *resp_json, size_t resp_cap);

static void run_websocket_session(int fd, SSL *ssl, const char *req_hdr) {
    if (!validate_ws_http_auth(req_hdr)) {
        const char *deny = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 12\r\nConnection: close\r\n\r\nUnauthorized";
        io_write_all(fd, ssl, deny, strlen(deny));
        return;
    }

    char ws_key[96] = "";
    sip_get_hdr(req_hdr, "Sec-WebSocket-Key", NULL, ws_key, sizeof(ws_key));
    if (ws_key[0] == '\0') return;

    char accept_key[32], hs[320];
    sha1_ws_accept(ws_key, accept_key);
    if (accept_key[0] == '\0') return;
    int hslen = snprintf(hs, sizeof(hs),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", accept_key);
    if (hslen <= 0 || (size_t)hslen >= sizeof(hs)) return;
    if (!io_write_all(fd, ssl, hs, (size_t)hslen)) return;

    int wpipe[2] = { -1, -1 };
    if (pipe(wpipe) != 0) return;
    fcntl(wpipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(wpipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(wpipe[0], F_SETFL, O_NONBLOCK);
    fcntl(wpipe[1], F_SETFL, O_NONBLOCK);

    int slot = -1;
    pthread_mutex_lock(&g_ws_list_lock);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (!g_ws[i].used) {
            pthread_mutex_init(&g_ws[i].qlock, NULL);
            memset(g_ws[i].q, 0, sizeof(g_ws[i].q));
            g_ws[i].q_r = 0;
            g_ws[i].q_w = 0;
            g_ws[i].q_cnt = 0;
            g_ws[i].wake_pipe[0] = wpipe[0];
            g_ws[i].wake_pipe[1] = wpipe[1];
            g_ws[i].used = true;
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_ws_list_lock);
    if (slot < 0) {
        close(wpipe[0]);
        close(wpipe[1]);
        return;
    }

    /* Immediately push live state snapshot via single-thread owner */
    pthread_mutex_lock(&g_lock);
    char snap[3072];
    build_state_json_locked(snap, sizeof(snap), false);
    publish_state_locked(false);
    pthread_mutex_unlock(&g_lock);
    if (!ws_write_frame_direct(fd, ssl, 0x1, snap, strlen(snap)))
        goto out_cleanup;

    struct timeval tv_rcv = { .tv_sec = 60, .tv_usec = 0 };
    struct timeval tv_snd = { .tv_sec = 4,  .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rcv, sizeof(tv_rcv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));

    uint8_t payload[4096];
    uint64_t last_rx_ms = mono_ms();
    while (!g_stop) {
        if (!ws_flush_outbound(&g_ws[slot], fd, ssl))
            break;

        bool ssl_has_buffered = (ssl && g_tls.fn_pending && g_tls.fn_pending(ssl) > 0);
        if (!ssl_has_buffered) {
            struct pollfd pfds[2] = {
                { .fd = fd,       .events = POLLIN },
                { .fd = wpipe[0], .events = POLLIN },
            };
            int pr = poll(pfds, 2, 15000);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfds[1].revents & POLLIN) {
                char drain[64];
                while (read(wpipe[0], drain, sizeof(drain)) > 0) {}
            }
            if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
                break;
            if (!(pfds[0].revents & POLLIN)) {
                if (mono_ms() - last_rx_ms > 65000)
                    break;
                continue;
            }
        }

        uint8_t h2[2];
        if (!io_read_exact(fd, ssl, h2, 2)) break;
        last_rx_ms = mono_ms();
        uint8_t opcode = h2[0] & 0x0F;
        bool masked = (h2[1] & 0x80) != 0;
        size_t plen = h2[1] & 0x7F;
        if (plen == 126) {
            uint8_t ext[2];
            if (!io_read_exact(fd, ssl, ext, 2)) break;
            plen = ((size_t)ext[0] << 8) | ext[1];
        } else if (plen == 127) {
            break; /* oversized frame not allowed */
        }
        if (plen > sizeof(payload) - 1) break;

        uint8_t mask[4] = {0};
        if (masked && !io_read_exact(fd, ssl, mask, 4)) break;
        if (plen > 0 && !io_read_exact(fd, ssl, payload, plen)) break;
        if (masked) {
            for (size_t i = 0; i < plen; i++) payload[i] ^= mask[i & 3];
        }

        if (opcode == 0x8 /* Close */) {
            ws_write_frame_direct(fd, ssl, 0x8, NULL, 0);
            break;
        } else if (opcode == 0x9 /* Ping */) {
            if (!ws_write_frame_direct(fd, ssl, 0xA, payload, plen)) break;
        } else if (opcode == 0x2 /* Binary: 16-bit LE 16kHz mono PCM uplink */) {
            size_t n_samp = plen / 2;
            if (n_samp > 0)
                ul_ring_push((const int16_t *)payload, n_samp);
        } else if (opcode == 0x1 /* Text: JSON control command */) {
            payload[plen] = '\0';
            if (strstr((char *)payload, "\"ping\"")) {
                if (!ws_write_frame_direct(fd, ssl, 0x1, "{\"pong\":true}", 13)) break;
            } else {
                char *rbuf = calloc(1, 32768);
                if (rbuf) {
                    handle_json_rpc_command((const char *)payload, rbuf, 32768);
                    bool ok = ws_write_frame_direct(fd, ssl, 0x1, rbuf, strlen(rbuf));
                    free(rbuf);
                    if (!ok) break;
                }
            }
        }
    }

out_cleanup:
    pthread_mutex_lock(&g_ws_list_lock);
    pthread_mutex_lock(&g_ws[slot].qlock);
    g_ws[slot].used = false;
    g_ws[slot].wake_pipe[0] = -1;
    g_ws[slot].wake_pipe[1] = -1;
    for (int i = 0; i < g_ws[slot].q_cnt; i++) {
        WsOutFrame *f = &g_ws[slot].q[(g_ws[slot].q_r + i) % WS_OUT_Q_CAP];
        if (f->heap_buf) {
            free(f->heap_buf);
            f->heap_buf = NULL;
        }
    }
    g_ws[slot].q_cnt = 0;
    pthread_mutex_unlock(&g_ws[slot].qlock);
    pthread_mutex_destroy(&g_ws[slot].qlock);
    pthread_mutex_unlock(&g_ws_list_lock);
    close(wpipe[0]);
    close(wpipe[1]);

    pthread_mutex_lock(&g_lock);
    publish_state_locked(false);
    pthread_mutex_unlock(&g_lock);
}

static void proxy_http_to_uhttpd(int cfd, SSL *ssl, const uint8_t *initial_buf, size_t initial_len) {
    const uint8_t *hdr_end = (const uint8_t *)memmem(initial_buf, initial_len, "\r\n\r\n", 4);
    bool has_cl = false;
    size_t want_body = 0;
    if (hdr_end) {
        char cl_str[32];
        if (sip_get_hdr((const char *)initial_buf, "Content-Length", NULL, cl_str, sizeof(cl_str))) {
            unsigned long long cl_val = strtoull(cl_str, NULL, 10);
            if (cl_val > 67108864ULL) {
                const char *too_large =
                    "HTTP/1.1 413 Payload Too Large\r\n"
                    "Content-Type: text/plain; charset=utf-8\r\n"
                    "Content-Length: 17\r\n"
                    "Connection: close\r\n\r\n"
                    "Payload Too Large";
                io_write_all(cfd, ssl, too_large, strlen(too_large));
                return;
            }
            want_body = (size_t)cl_val;
            has_cl = true;
        }
    }

    int ufd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ufd < 0) return;
    struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(80) };
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(ufd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(ufd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(ufd);
        return;
    }

    /* Neutralize incoming Connection: keep-alive and inject Connection: close so uhttpd closes cleanly */
    if (hdr_end) {
        size_t h_part = (size_t)(hdr_end - initial_buf);
        bool write_ok = true;
        uint8_t *hcopy = malloc(h_part + 1);
        if (hcopy) {
            memcpy(hcopy, initial_buf, h_part);
            hcopy[h_part] = '\0';
            char *cp = (char *)hcopy;
            while ((cp = strcasestr(cp, "\r\nConnection:")) != NULL) {
                memcpy(cp + 2, "X-Orig-Con", 10);
                cp += 13;
            }
            write_ok = io_write_all(ufd, NULL, hcopy, h_part);
            free(hcopy);
        } else {
            write_ok = io_write_all(ufd, NULL, initial_buf, h_part);
        }
        const char *inj = "\r\nX-Forwarded-Proto: https\r\nConnection: close\r\n\r\n";
        if (write_ok)
            write_ok = io_write_all(ufd, NULL, inj, strlen(inj));
        size_t rem_body = initial_len - (h_part + 4);
        if (write_ok && rem_body > 0) {
            size_t init_send = (has_cl && rem_body > want_body) ? want_body : rem_body;
            write_ok = io_write_all(ufd, NULL, hdr_end + 4, init_send);
            rem_body = init_send;
        }

        /* Stream remaining POST/PUT body bytes in chunks up to want_body (up to 64 MiB) */
        if (write_ok && has_cl && rem_body < want_body) {
            uint8_t tmp[8192];
            while (rem_body < want_body) {
                size_t chunk = want_body - rem_body;
                if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
                ssize_t nr = io_read(cfd, ssl, tmp, chunk);
                if (nr <= 0) {
                    if (!ssl && errno == EINTR) continue;
                    close(ufd);
                    return;
                }
                if (!io_write_all(ufd, NULL, tmp, (size_t)nr))
                    break;
                rem_body += (size_t)nr;
            }
        }
    } else {
        io_write_all(ufd, NULL, initial_buf, initial_len);
    }

    uint8_t rbuf[8192];
    for (;;) {
        ssize_t nr = recv(ufd, rbuf, sizeof(rbuf), 0);
        if (nr <= 0) break;
        if (!io_write_all(cfd, ssl, rbuf, (size_t)nr)) break;
    }
    close(ufd);
}

typedef struct {
    int  fd;
    bool use_tls;
} TcpConnArg;

static void *tcp_conn_thread(void *arg) {
    TcpConnArg *ca = (TcpConnArg *)arg;
    int fd = ca->fd;
    bool use_tls = ca->use_tls;
    free(ca);

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 12, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    SSL *ssl = NULL;
    if (use_tls) {
        if (!g_tls.ready) { close(fd); return NULL; }
        ssl = g_tls.fn_new(g_tls.ctx);
        if (!ssl) { close(fd); return NULL; }
        g_tls.fn_set_fd(ssl, fd);
        if (g_tls.fn_accept(ssl) != 1) {
            g_tls.fn_free(ssl);
            close(fd);
            return NULL;
        }
    }

    uint8_t req[8192];
    size_t tot = 0;
    while (tot + 1 < sizeof(req)) {
        ssize_t nr = io_read(fd, ssl, req + tot, sizeof(req) - 1 - tot);
        if (nr <= 0) break;
        tot += (size_t)nr;
        req[tot] = '\0';
        if (memmem(req, tot, "\r\n\r\n", 4)) break;
    }

    if (tot > 0) {
        req[tot] = '\0';
        if (strncmp((char *)req, "GET /ws-voice", 13) == 0 && strcasestr((char *)req, "websocket")) {
            run_websocket_session(fd, ssl, (const char *)req);
        } else if (use_tls) {
            proxy_http_to_uhttpd(fd, ssl, req, tot);
        } else {
            const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot Found";
            io_write_all(fd, NULL, nf, strlen(nf));
        }
    }

    if (ssl) {
        if (g_tls.fn_shutdown) g_tls.fn_shutdown(ssl);
        g_tls.fn_free(ssl);
    }
    close(fd);
    return NULL;
}

static int bind_tcp_listener(int port, bool loopback_only) {
    if (loopback_only) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
        a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) < 0 || listen(fd, 16) < 0) {
            close(fd);
            return -1;
        }
        return fd;
    }

    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int zero = 0, one = 1;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons((uint16_t)port);
        a6.sin6_addr = in6addr_any;
        if (bind(fd, (struct sockaddr *)&a6, sizeof(a6)) == 0 && listen(fd, 24) == 0)
            return fd;
        close(fd);
    }
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
        a4.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) == 0 && listen(fd, 24) == 0)
            return fd;
        close(fd);
    }
    return -1;
}

/* -------------------- Master Voice Switch Runtime Transition -------------------- */
static void apply_voice_master_state(bool enable) {
    if (enable) {
        int rc = system(VOICE_ENV_SH " start-hal >/dev/null 2>&1");
        (void)rc;
        qmi_nas_set_usage_pref(!g_cfg.prefer_data);
        pthread_mutex_lock(&g_lock);
        g_hal_ready = (access("/tmp/mbb_agm_server_ready", F_OK) == 0);
        qmi_open_all();
        sip_open_sockets_locked();
        publish_state_locked(true);
        pthread_mutex_unlock(&g_lock);
    } else {
        dsp_stop_session();
        pthread_mutex_lock(&g_lock);
        if (g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) {
            char err[64];
            modem_hangup_locked(err, sizeof(err));
            usleep(150000);
        }
        sip_close_sockets_locked();
        qmi_close_all();
        g_hal_ready = false;
        g_ims_voice_full = false;
        g_call_id = 0;
        g_qmi_state = 0;
        snprintf(g_call_state, sizeof(g_call_state), "disabled");
        g_remote_num[0] = '\0';
        publish_state_locked(true);
        pthread_mutex_unlock(&g_lock);
        qmi_nas_set_usage_pref(false);
        int rc = system(VOICE_ENV_SH " stop-hal >/dev/null 2>&1");
        (void)rc;
    }
}

/* -------------------- Local JSON RPC Handler (/tmp/u60-voiced.sock & WS) -------------------- */
static void handle_json_rpc_command(const char *req_json, char *resp_json, size_t resp_cap) {
    char cmd[32] = "status";
    jget_str(req_json, "cmd", cmd, sizeof(cmd));

    if (strcmp(cmd, "status") == 0) {
        pthread_mutex_lock(&g_lock);
        build_state_json_locked(resp_json, resp_cap, true);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (!strcmp(cmd, "ims_switch") || !strcmp(cmd, "ims_enable") || !strcmp(cmd, "ims_restart")) {
        bool restart = !strcmp(cmd, "ims_restart");
        bool enable = strcmp(cmd, "ims_switch") != 0;
        pthread_mutex_lock(&g_lock);
        bool busy_call = (restart && g_qmi_state && g_qmi_state != QMI_CALL_STATE_END);
        pthread_mutex_unlock(&g_lock);
        if (busy_call) {
            snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"通话进行中，请稍后再重新注册 IMS\"}\n");
            return;
        }
        enum imss_action action = restart ? IMSS_RESTART_REGISTRATION :
                                  (enable ? IMSS_ENABLE_REGISTRATION : IMSS_READ);
        int state = qmi_imss_registration(action);
        if (enable && state == 1) {
            pthread_mutex_lock(&g_lock);
            qmi_imsa_poll_status();
            pthread_mutex_unlock(&g_lock);
        }
        if (state < 0 || (enable && !state))
            snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"无法确认基带 IMS 注册开关状态\"}\n");
        else
            snprintf(resp_json, resp_cap, "{\"ok\":true,\"ims_switch\":%s}\n", state ? "true" : "false");
        return;
    }

    if (strcmp(cmd, "dial") == 0) {
        char num[48] = "", err[96] = "";
        jget_str(req_json, "number", num, sizeof(num));
        pthread_mutex_lock(&g_lock);
        bool ok = modem_dial_locked(num, err, sizeof(err));
        pthread_mutex_unlock(&g_lock);
        if (ok) snprintf(resp_json, resp_cap, "{\"ok\":true}\n");
        else    snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"%s\"}\n", err);
        return;
    }

    if (strcmp(cmd, "answer") == 0) {
        char err[96] = "";
        pthread_mutex_lock(&g_lock);
        bool ok = modem_answer_locked(err, sizeof(err));
        pthread_mutex_unlock(&g_lock);
        if (ok) snprintf(resp_json, resp_cap, "{\"ok\":true}\n");
        else    snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"%s\"}\n", err);
        return;
    }

    if (strcmp(cmd, "hangup") == 0) {
        char err[96] = "";
        pthread_mutex_lock(&g_lock);
        bool ok = modem_hangup_locked(err, sizeof(err));
        pthread_mutex_unlock(&g_lock);
        if (ok) snprintf(resp_json, resp_cap, "{\"ok\":true}\n");
        else    snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"%s\"}\n", err);
        return;
    }

    if (strcmp(cmd, "mute") == 0) {
        pthread_mutex_lock(&g_lock);
        bool m = !g_muted;
        jget_bool(req_json, "muted", &m);
        g_muted = m;
        publish_state_locked(true);
        pthread_mutex_unlock(&g_lock);
        dsp_sync_mute();
        snprintf(resp_json, resp_cap, "{\"ok\":true,\"muted\":%s}\n", m ? "true" : "false");
        return;
    }

    if (strcmp(cmd, "dtmf") == 0) {
        char dstr[8] = "";
        jget_str(req_json, "digit", dstr, sizeof(dstr));
        pthread_mutex_lock(&g_lock);
        bool ok = (dstr[0] != '\0') && modem_send_dtmf_locked(dstr[0]);
        pthread_mutex_unlock(&g_lock);
        snprintf(resp_json, resp_cap, "{\"ok\":%s}\n", ok ? "true" : "false");
        return;
    }

    if (strcmp(cmd, "volume") == 0) {
        int vol = 85;
        if (jget_int(req_json, "volume", &vol)) {
            if (vol < 5) vol = 5;
            if (vol > 100) vol = 100;
            pthread_mutex_lock(&g_lock);
            g_cfg.volume = vol;
            save_config_locked();
            publish_state_locked(true);
            pthread_mutex_unlock(&g_lock);
            dsp_sync_volume();
        }
        snprintf(resp_json, resp_cap, "{\"ok\":true,\"volume\":%d}\n", vol);
        return;
    }

    if (strcmp(cmd, "clear_history") == 0) {
        pthread_mutex_lock(&g_lock);
        g_hist_n = 0;
        save_history_locked();
        build_state_json_locked(resp_json, resp_cap, true);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (strcmp(cmd, "divert_voicemail") == 0) {
        char err[96] = "";
        pthread_mutex_lock(&g_lock);
        bool ok = vm_start_auto_answer_locked(err, sizeof(err));
        pthread_mutex_unlock(&g_lock);
        if (ok) snprintf(resp_json, resp_cap, "{\"ok\":true}\n");
        else    snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"%s\"}\n", err);
        return;
    }

    if (strcmp(cmd, "vm_read") == 0) {
        char id[40] = "";
        jget_str(req_json, "id", id, sizeof(id));
        pthread_mutex_lock(&g_lock);
        bool dirty = false;
        for (int i = 0; i < g_vm_n; i++) {
            if ((strcmp(id, "all") == 0 || strcmp(g_vms[i].id, id) == 0) && !g_vms[i].read) {
                g_vms[i].read = true;
                dirty = true;
            }
        }
        if (dirty) {
            save_voicemails_locked();
            publish_state_locked(true);
        }
        build_state_json_locked(resp_json, resp_cap, true);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (strcmp(cmd, "vm_delete") == 0) {
        char id[40] = "";
        jget_str(req_json, "id", id, sizeof(id));
        pthread_mutex_lock(&g_lock);
        int w = 0;
        bool dirty = false;
        for (int i = 0; i < g_vm_n; i++) {
            if (strcmp(id, "all") == 0 || strcmp(g_vms[i].id, id) == 0) {
                char wpath[160];
                snprintf(wpath, sizeof(wpath), "%s/%.31s.wav", VM_DIR_PATH, g_vms[i].id);
                unlink(wpath);
                dirty = true;
                continue;
            }
            if (w != i) g_vms[w] = g_vms[i];
            w++;
        }
        g_vm_n = w;
        if (dirty) {
            save_voicemails_locked();
            publish_state_locked(true);
        }
        build_state_json_locked(resp_json, resp_cap, true);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (strcmp(cmd, "set_config") == 0) {
        pthread_mutex_lock(&g_lock);
        bool prev_data = g_cfg.prefer_data;
        bool prev_en = g_cfg.enabled;
        bool prev_sip = g_cfg.sip_enabled;
        int  prev_sport = g_cfg.sip_port;
        int  prev_rport = g_cfg.rtp_port;

        jget_bool(req_json, "enabled", &g_cfg.enabled);
        jget_bool(req_json, "prefer_data", &g_cfg.prefer_data);
        jget_bool(req_json, "sip_enabled", &g_cfg.sip_enabled);
        jget_int(req_json, "sip_port", &g_cfg.sip_port);
        jget_int(req_json, "rtp_port", &g_cfg.rtp_port);
        char su[32] = "", sp[48] = "", vcnum[32] = "";
        if (jget_str(req_json, "sip_user", su, sizeof(su)) && su[0])
            snprintf(g_cfg.sip_user, sizeof(g_cfg.sip_user), "%s", su);
        if (jget_str(req_json, "sip_pass", sp, sizeof(sp)) && sp[0])
            snprintf(g_cfg.sip_pass, sizeof(g_cfg.sip_pass), "%s", sp);
        jget_bool(req_json, "sip_lan_trust", &g_cfg.sip_lan_trust);
        jget_bool(req_json, "bark_incoming", &g_cfg.bark_incoming);
        jget_bool(req_json, "bark_missed", &g_cfg.bark_missed);
        jget_bool(req_json, "vm_enabled", &g_cfg.vm_enabled);
        if (jget_int(req_json, "vm_ring_sec", &g_cfg.vm_ring_sec)) {
            if (g_cfg.vm_ring_sec < 0) g_cfg.vm_ring_sec = 0;
            if (g_cfg.vm_ring_sec > 0 && g_cfg.vm_ring_sec < 5) g_cfg.vm_ring_sec = 5;
            if (g_cfg.vm_ring_sec > 60) g_cfg.vm_ring_sec = 60;
        }
        if (jget_int(req_json, "vm_max_sec", &g_cfg.vm_max_sec)) {
            if (g_cfg.vm_max_sec < 15) g_cfg.vm_max_sec = 15;
            if (g_cfg.vm_max_sec > 180) g_cfg.vm_max_sec = 180;
        }
        if (jget_str(req_json, "vm_carrier_num", vcnum, sizeof(vcnum)))
            sanitize_phone_number(vcnum, g_cfg.vm_carrier_num, sizeof(g_cfg.vm_carrier_num));
        bool vol_changed = false;
        if (jget_int(req_json, "volume", &g_cfg.volume)) {
            if (g_cfg.volume < 5) g_cfg.volume = 5;
            if (g_cfg.volume > 100) g_cfg.volume = 100;
            vol_changed = true;
        }
        if (g_cfg.sip_port < 1024 || g_cfg.sip_port > 65530) g_cfg.sip_port = 5060;
        if (g_cfg.rtp_port < 1024 || g_cfg.rtp_port > 65530) g_cfg.rtp_port = 16384;
        save_config_locked();

        bool new_en = g_cfg.enabled;
        bool new_data = g_cfg.prefer_data;
        bool sip_rebind = (g_cfg.sip_enabled != prev_sip || g_cfg.sip_port != prev_sport || g_cfg.rtp_port != prev_rport);
        if (new_en == prev_en && new_en && sip_rebind) {
            sip_close_sockets_locked();
            sip_open_sockets_locked();
        }
        publish_state_locked(true);
        pthread_mutex_unlock(&g_lock);

        if (vol_changed && new_en)
            dsp_sync_volume();
        if (new_en && prev_en && prev_data != new_data) {
            qmi_nas_set_usage_pref(!new_data);
            int rc = system("/proc/1/root/lib/ld-musl-aarch64.so.1 --library-path /proc/1/root/usr/lib:/proc/1/root/lib /usr/libexec/u60-qmi-diag set-voice-nv 1 >/dev/null 2>&1 &");
            (void)rc;
        }
        if (new_en != prev_en)
            apply_voice_master_state(new_en);

        pthread_mutex_lock(&g_lock);
        build_state_json_locked(resp_json, resp_cap, true);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    snprintf(resp_json, resp_cap, "{\"ok\":false,\"error\":\"unknown cmd\"}\n");
}

static void unix_ctl_accept(int ufd) {
    int cfd = accept(ufd, NULL, NULL);
    if (cfd < 0) return;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[2048] = {0};
    ssize_t nr = recv(cfd, req, sizeof(req) - 1, 0);
    if (nr > 0) {
        req[nr] = '\0';
        char *resp = calloc(1, 32768);
        if (resp) {
            handle_json_rpc_command(req, resp, 32768);
            send(cfd, resp, strlen(resp), MSG_NOSIGNAL);
            free(resp);
        }
    }
    close(cfd);
}

/* -------------------- CLI IPC Client Mode (`u60-voiced ctl '<json>'`) -------------------- */
static int run_ctl_client(const char *json_cmd) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("{\"ok\":false,\"error\":\"socket failed\"}\n");
        return 1;
    }
    struct timeval tv = { .tv_sec = 28, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", VOICE_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        close(fd);
        printf("{\"ok\":false,\"error\":\"u60-voiced 未运行\"}\n");
        return 1;
    }

    const char *req = (json_cmd && json_cmd[0]) ? json_cmd : "{\"cmd\":\"status\"}";
    send(fd, req, strlen(req), MSG_NOSIGNAL);
    shutdown(fd, SHUT_WR);

    char rbuf[4096];
    ssize_t n;
    bool any = false;
    while ((n = recv(fd, rbuf, sizeof(rbuf), 0)) > 0) {
        fwrite(rbuf, 1, (size_t)n, stdout);
        any = true;
    }
    close(fd);
    if (!any) {
        printf("{\"ok\":false,\"error\":\"empty response\"}\n");
        return 1;
    }
    return 0;
}

static void on_sig(int sig) { (void)sig; g_stop = 1; }

static void spawn_tcp_conn(int listen_fd, bool use_tls) {
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) return;
    TcpConnArg *ca = malloc(sizeof(*ca));
    if (!ca) { close(cfd); return; }
    ca->fd = cfd;
    ca->use_tls = use_tls;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t tid;
    if (pthread_create(&tid, &attr, tcp_conn_thread, ca) != 0) {
        free(ca);
        close(cfd);
    }
    pthread_attr_destroy(&attr);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* Auto-reap short helper children cleanly */

    if (argc >= 2 && strcmp(argv[1], "ctl") == 0)
        return run_ctl_client(argc >= 3 ? argv[2] : "{\"cmd\":\"status\"}");

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    pthread_mutex_lock(&g_lock);
    load_config();
    load_history();
    load_voicemails();
    pthread_mutex_unlock(&g_lock);

    tls_init();

    /* Bind local Unix control socket */
    unlink(VOICE_SOCK_PATH);
    int unix_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (unix_fd >= 0) {
        struct sockaddr_un un;
        memset(&un, 0, sizeof(un));
        un.sun_family = AF_UNIX;
        snprintf(un.sun_path, sizeof(un.sun_path), "%s", VOICE_SOCK_PATH);
        if (bind(unix_fd, (struct sockaddr *)&un, sizeof(un)) == 0 && listen(unix_fd, 16) == 0) {
            chmod(VOICE_SOCK_PATH, 0600);
        } else {
            close(unix_fd);
            unix_fd = -1;
        }
    }

    int https_fd = g_tls.ready ? bind_tcp_listener(443, false) : -1;
    int ws_local_fd = bind_tcp_listener(8443, false);

    /* Bring up AudioReach HAL + Modem Voice NV + QMI + SIP if enabled */
    apply_voice_master_state(g_cfg.enabled);

    uint64_t last_imsa_ms = mono_ms();
    uint64_t last_1s_ms   = last_imsa_ms;
    uint64_t sms_only_since_ms = 0;
    uint64_t last_auto_heal_ms = 0;
    char     last_healed_num[40] = "";

    while (!g_stop) {
        struct pollfd pfds[7];
        int nfds = 0;
        int idx_unix = -1, idx_https = -1, idx_wsl = -1, idx_qv = -1, idx_qi = -1, idx_sip = -1, idx_rtp = -1;

        if (unix_fd >= 0)       { idx_unix  = nfds; pfds[nfds++] = (struct pollfd){ .fd = unix_fd,     .events = POLLIN }; }
        if (https_fd >= 0)      { idx_https = nfds; pfds[nfds++] = (struct pollfd){ .fd = https_fd,    .events = POLLIN }; }
        if (ws_local_fd >= 0)   { idx_wsl   = nfds; pfds[nfds++] = (struct pollfd){ .fd = ws_local_fd, .events = POLLIN }; }

        pthread_mutex_lock(&g_lock);
        if (g_qcci.ind_pipe[0] >= 0) { idx_qv = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_qcci.ind_pipe[0], .events = POLLIN }; }
        if (g_qmi_imsa_fd >= 0)      { idx_qi = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_qmi_imsa_fd,      .events = POLLIN }; }
        if (g_sip_fd >= 0)           { idx_sip = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sip_fd,          .events = POLLIN }; }
        if (g_rtp_fd >= 0)           { idx_rtp = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_rtp_fd,          .events = POLLIN }; }
        bool call_busy = (g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) ||
                         (g_vm_phase != VM_PHASE_NONE) || g_dial_voip_pending;
        bool need_init = g_cfg.enabled && (!g_qcci.voice_clnt || g_qmi_imsa_fd < 0 || !g_hal_ready);
        bool scr_awake = (access("/tmp/u60-screen.awake", F_OK) == 0);
        int wait_ms;
        if (g_dtmf_stop_ms != 0)
            wait_ms = 25;
        else if (call_busy || need_init || g_voice_wl_active)
            wait_ms = 500;
        else
            wait_ms = scr_awake ? 15000 : -1; /* 0 wakeups/hour when screen is off & no active call */
        if (g_sip_dlg == SIP_DLG_ACTIVE && g_invite_ok.next) {
            uint64_t now = mono_ms();
            int left = g_invite_ok.next > now ? (int)(g_invite_ok.next - now) : 0;
            if (wait_ms < 0 || wait_ms > left) wait_ms = left;
        }
        pthread_mutex_unlock(&g_lock);

        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr > 0) {
            if (idx_rtp >= 0   && (pfds[idx_rtp].revents & POLLIN))   rtp_on_readable();
            if (idx_sip >= 0   && (pfds[idx_sip].revents & POLLIN))   sip_on_readable();
            if (idx_qv >= 0    && (pfds[idx_qv].revents & POLLIN))    qcci_voice_on_ind_pipe_readable();
            if (idx_qi >= 0    && (pfds[idx_qi].revents & POLLIN))    qmi_imsa_on_readable();
            if (idx_https >= 0 && (pfds[idx_https].revents & POLLIN)) spawn_tcp_conn(https_fd, true);
            if (idx_wsl >= 0   && (pfds[idx_wsl].revents & POLLIN))   spawn_tcp_conn(ws_local_fd, false);
            if (idx_unix >= 0  && (pfds[idx_unix].revents & POLLIN))  unix_ctl_accept(unix_fd);
        }

        uint64_t now_ms = mono_ms();
        pthread_mutex_lock(&g_lock);
        sip_retry_ok_locked(now_ms);
        modem_dtmf_tick_locked(now_ms);
        voice_sync_wakelock_locked(now_ms);
        call_busy = (g_qmi_state != 0 && g_qmi_state != QMI_CALL_STATE_END) ||
                    (g_vm_phase != VM_PHASE_NONE) || g_dial_voip_pending;
        if (now_ms - last_1s_ms >= 1000) {
            last_1s_ms = now_ms;
            if (g_cfg.enabled) {
                if (!g_qcci.voice_clnt || g_qmi_imsa_fd < 0)
                    qmi_open_all();
                g_hal_ready = (access("/tmp/mbb_agm_server_ready", F_OK) == 0);

                /* Auto-Answer Unanswered Incoming Call into Built-in Web Voicemail */
                time_t now_s = time(NULL);
                if (g_cfg.vm_enabled && g_vm_phase == VM_PHASE_NONE &&
                    strcmp(g_call_dir, "in") == 0 &&
                    (g_qmi_state == QMI_CALL_STATE_INCOMING || g_qmi_state == QMI_CALL_STATE_WAITING) &&
                    g_call_ring_ts > 0 && now_s >= g_call_ring_ts &&
                    (int)(now_s - g_call_ring_ts) >= g_cfg.vm_ring_sec) {
                    vm_start_auto_answer_locked(NULL, 0);
                }

                /* Enforce Max Voicemail Recording Duration (default 60s) */
                if (g_vm_phase == VM_PHASE_RECORDING && g_vm_phase_ms > 0 &&
                    now_ms >= g_vm_phase_ms &&
                    (now_ms - g_vm_phase_ms) >= (uint64_t)g_cfg.vm_max_sec * 1000ULL) {
                    char herr[64];
                    modem_hangup_locked(herr, sizeof(herr));
                }

                if (g_qmi_state == QMI_CALL_STATE_CONVERSATION)
                    publish_state_locked(true);

                /* Auto-heal SIM hot-swap MCFG VoNR/VoLTE resets (e.g. CTCC <-> CMCC <-> CUCC):
                 * When SIM MSISDN changes or modem registers IMS SMS-only while voice is enabled and idle,
                 * re-provision Voice NV + NAS preference + QMI IMSS VoNR with a 120s cooldown guard. */
                bool sim_num_changed = (g_own_number[0] != '\0' && strcmp(g_own_number, last_healed_num) != 0);
                if (g_ims_voice_full) {
                    sms_only_since_ms = 0;
                    if (g_own_number[0] != '\0')
                        snprintf(last_healed_num, sizeof(last_healed_num), "%s", g_own_number);
                } else if (g_ims_registered && !call_busy) {
                    if (sms_only_since_ms == 0)
                        sms_only_since_ms = now_ms;
                    if ((sim_num_changed || (now_ms - sms_only_since_ms >= 15000ULL)) &&
                        (last_auto_heal_ms == 0 || (now_ms - last_auto_heal_ms >= 120000ULL))) {
                        last_auto_heal_ms = now_ms;
                        sms_only_since_ms = now_ms;
                        if (g_own_number[0] != '\0')
                            snprintf(last_healed_num, sizeof(last_healed_num), "%s", g_own_number);
                        bool pref_data = g_cfg.prefer_data;
                        pthread_mutex_unlock(&g_lock);
                        fprintf(stderr, "[u60-voiced] Auto-healing SIM hot-swap IMS VoNR provisioning...\n");
                        qmi_nas_set_usage_pref(!pref_data);
                        qmi_imss_registration(IMSS_PROVISION_VOICE);
                        qmi_imss_registration(IMSS_RESTART_REGISTRATION);
                        int hrc = system(VOICE_ENV_SH " start-hal >/dev/null 2>&1 &");
                        (void)hrc;
                        pthread_mutex_lock(&g_lock);
                        qmi_imsa_poll_status();
                    }
                } else {
                    sms_only_since_ms = 0;
                }
            }
        }
        scr_awake = (access("/tmp/u60-screen.awake", F_OK) == 0);
        if (g_cfg.enabled && (call_busy || (scr_awake && (now_ms - last_imsa_ms >= 30000))) &&
            (now_ms - last_imsa_ms >= 8000)) {
            last_imsa_ms = now_ms;
            qmi_imsa_poll_status();
            qmi_voice_poll_all_calls_locked();
        }
        pthread_mutex_unlock(&g_lock);
    }

    dsp_stop_session();
    pthread_mutex_lock(&g_lock);
    sip_close_sockets_locked();
    qmi_close_all();
    pthread_mutex_unlock(&g_lock);
    sysfs_write_short("/sys/power/wake_unlock", "u60_voice_call\n");
    if (https_fd >= 0) close(https_fd);
    if (ws_local_fd >= 0) close(ws_local_fd);
    if (unix_fd >= 0) close(unix_fd);
    unlink(VOICE_SOCK_PATH);
    return 0;
}
