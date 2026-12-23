// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-smtp-send.c - Lightweight Native SMTP / SMTPS (465) / STARTTLS (587) Mail Sender
 *                   for U60 Pro (OpenWrt 25.12.6)
 *
 * Dynamically loads OpenSSL 3 (libssl.so.3 + libcrypto.so.3) at runtime so zero extra
 * packages or Python SSL modules are required on the device.
 * Reads JSON configuration & message payload from argv[1] (or stdin if omitted/"-")
 * so SMTP credentials never appear in process command lines.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAX_RCPTS       16
#define MAX_INPUT_BYTES (256 * 1024)

/* -------------------- OpenSSL 3 Dynamic Binding -------------------- */
typedef void SSL_METHOD;
typedef void SSL_CTX;
typedef void SSL;

typedef const SSL_METHOD *(*TLS_client_method_fn)(void);
typedef SSL_CTX *(*SSL_CTX_new_fn)(const SSL_METHOD *meth);
typedef void (*SSL_CTX_free_fn)(SSL_CTX *ctx);
typedef void (*SSL_CTX_set_verify_fn)(SSL_CTX *ctx, int mode, void *cb);
typedef int (*SSL_CTX_load_verify_locations_fn)(SSL_CTX *ctx, const char *ca_file, const char *ca_path);
typedef int (*SSL_CTX_set_default_verify_paths_fn)(SSL_CTX *ctx);
typedef SSL *(*SSL_new_fn)(SSL_CTX *ctx);
typedef void (*SSL_free_fn)(SSL *ssl);
typedef int (*SSL_set_fd_fn)(SSL *ssl, int fd);
typedef long (*SSL_ctrl_fn)(SSL *ssl, int cmd, long larg, void *parg);
typedef int (*SSL_set1_host_fn)(SSL *ssl, const char *hostname);
typedef int (*SSL_connect_fn)(SSL *ssl);
typedef long (*SSL_get_verify_result_fn)(const SSL *ssl);
typedef int (*SSL_read_fn)(SSL *ssl, void *buf, int num);
typedef int (*SSL_write_fn)(SSL *ssl, const void *buf, int num);
typedef int (*SSL_shutdown_fn)(SSL *ssl);
typedef unsigned long (*ERR_get_error_fn)(void);
typedef void (*ERR_error_string_n_fn)(unsigned long e, char *buf, size_t len);

#define OSSL_VERIFY_NONE             0x00
#define OSSL_VERIFY_PEER             0x01
#define OSSL_CTRL_SET_TLSEXT_HOST    55
#define OSSL_TLSEXT_NAMETYPE_HOST    0

typedef struct {
    void *dl_crypto;
    void *dl_ssl;
    TLS_client_method_fn                fn_method;
    SSL_CTX_new_fn                      fn_ctx_new;
    SSL_CTX_free_fn                     fn_ctx_free;
    SSL_CTX_set_verify_fn               fn_ctx_set_verify;
    SSL_CTX_load_verify_locations_fn    fn_ctx_load_verify;
    SSL_CTX_set_default_verify_paths_fn fn_ctx_default_verify;
    SSL_new_fn                          fn_new;
    SSL_free_fn                         fn_free;
    SSL_set_fd_fn                       fn_set_fd;
    SSL_ctrl_fn                         fn_ctrl;
    SSL_set1_host_fn                    fn_set1_host;
    SSL_connect_fn                      fn_connect;
    SSL_get_verify_result_fn            fn_get_verify_result;
    SSL_read_fn                         fn_read;
    SSL_write_fn                        fn_write;
    SSL_shutdown_fn                     fn_shutdown;
    ERR_get_error_fn                    fn_err_get;
    ERR_error_string_n_fn               fn_err_str;
} OsslApi;

static bool ossl_load(OsslApi *api, char *err, size_t err_sz) {
    memset(api, 0, sizeof(*api));
    static const char *crypto_candidates[] = {
        "libcrypto.so.3", "libcrypto.so",
        "/usr/lib/libcrypto.so.3",
        "/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib",
        "/usr/local/opt/openssl@3/lib/libcrypto.3.dylib",
        NULL
    };
    static const char *ssl_candidates[] = {
        "libssl.so.3", "libssl.so",
        "/usr/lib/libssl.so.3",
        "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib",
        "/usr/local/opt/openssl@3/lib/libssl.3.dylib",
        NULL
    };
    for (int i = 0; crypto_candidates[i] && !api->dl_crypto; i++)
        api->dl_crypto = dlopen(crypto_candidates[i], RTLD_NOW | RTLD_GLOBAL);
    for (int i = 0; ssl_candidates[i] && !api->dl_ssl; i++)
        api->dl_ssl = dlopen(ssl_candidates[i], RTLD_NOW);

    if (!api->dl_ssl || !api->dl_crypto) {
        snprintf(err, err_sz, "未找到 OpenSSL 运行库 (libssl.so.3)");
        return false;
    }

#define LOAD_SYM(handle, field, sym) do { \
    *(void **)(&api->field) = dlsym((handle), (sym)); \
    if (!api->field) { \
        snprintf(err, err_sz, "OpenSSL 缺少符号 %s", (sym)); \
        return false; \
    } \
} while (0)

    LOAD_SYM(api->dl_ssl, fn_method, "TLS_client_method");
    LOAD_SYM(api->dl_ssl, fn_ctx_new, "SSL_CTX_new");
    LOAD_SYM(api->dl_ssl, fn_ctx_free, "SSL_CTX_free");
    LOAD_SYM(api->dl_ssl, fn_ctx_set_verify, "SSL_CTX_set_verify");
    LOAD_SYM(api->dl_ssl, fn_ctx_load_verify, "SSL_CTX_load_verify_locations");
    LOAD_SYM(api->dl_ssl, fn_ctx_default_verify, "SSL_CTX_set_default_verify_paths");
    LOAD_SYM(api->dl_ssl, fn_new, "SSL_new");
    LOAD_SYM(api->dl_ssl, fn_free, "SSL_free");
    LOAD_SYM(api->dl_ssl, fn_set_fd, "SSL_set_fd");
    LOAD_SYM(api->dl_ssl, fn_ctrl, "SSL_ctrl");
    LOAD_SYM(api->dl_ssl, fn_set1_host, "SSL_set1_host");
    LOAD_SYM(api->dl_ssl, fn_connect, "SSL_connect");
    LOAD_SYM(api->dl_ssl, fn_get_verify_result, "SSL_get_verify_result");
    LOAD_SYM(api->dl_ssl, fn_read, "SSL_read");
    LOAD_SYM(api->dl_ssl, fn_write, "SSL_write");
    LOAD_SYM(api->dl_ssl, fn_shutdown, "SSL_shutdown");
    LOAD_SYM(api->dl_crypto, fn_err_get, "ERR_get_error");
    LOAD_SYM(api->dl_crypto, fn_err_str, "ERR_error_string_n");
#undef LOAD_SYM
    return true;
}

/* -------------------- Output JSON Helper -------------------- */
static void print_json_str(const char *s) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        unsigned char c = *p;
        if (c == '"') fputs("\\\"", stdout);
        else if (c == '\\') fputs("\\\\", stdout);
        else if (c == '\n') fputs("\\n", stdout);
        else if (c == '\r') fputs("\\r", stdout);
        else if (c == '\t') fputs("\\t", stdout);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

static int emit_result(bool ok, int code, const char *msg) {
    printf("{\"ok\":%s,\"http_code\":%d,\"code\":%d,\"message\":", ok ? "true" : "false", code, code);
    print_json_str(msg ? msg : "");
    puts("}");
    return ok ? 0 : 1;
}

/* -------------------- Minimal Safe JSON Parser -------------------- */
static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static size_t append_utf8(char *dst, size_t cap, size_t pos, uint32_t cp) {
    uint8_t b[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        b[0] = (uint8_t)cp; n = 1;
    } else if (cp <= 0x7FF) {
        b[0] = (uint8_t)(0xC0 | (cp >> 6));
        b[1] = (uint8_t)(0x80 | (cp & 0x3F)); n = 2;
    } else if (cp <= 0xFFFF) {
        b[0] = (uint8_t)(0xE0 | (cp >> 12));
        b[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (uint8_t)(0x80 | (cp & 0x3F)); n = 3;
    } else if (cp <= 0x10FFFF) {
        b[0] = (uint8_t)(0xF0 | (cp >> 18));
        b[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        b[3] = (uint8_t)(0x80 | (cp & 0x3F)); n = 4;
    }
    if (dst && pos + n < cap) memcpy(dst + pos, b, n);
    return pos + n;
}

static const char *parse_json_string(const char *p, char **out_str) {
    if (*p != '"') return NULL;
    p++;
    size_t cap = 256, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;

    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (len + 8 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        if (c == '\\') {
            char e = *p++;
            if (!e) { free(buf); return NULL; }
            switch (e) {
                case '"': case '\\': case '/': buf[len++] = e; break;
                case 'b': buf[len++] = '\b'; break;
                case 'f': buf[len++] = '\f'; break;
                case 'n': buf[len++] = '\n'; break;
                case 'r': buf[len++] = '\r'; break;
                case 't': buf[len++] = '\t'; break;
                case 'u': {
                    int h0 = hex_val(p[0]), h1 = p[0] ? hex_val(p[1]) : -1;
                    int h2 = (p[0] && p[1]) ? hex_val(p[2]) : -1;
                    int h3 = (p[0] && p[1] && p[2]) ? hex_val(p[3]) : -1;
                    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) { free(buf); return NULL; }
                    uint32_t u1 = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 4;
                    if (u1 >= 0xD800 && u1 <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        int l0 = hex_val(p[2]), l1 = p[2] ? hex_val(p[3]) : -1;
                        int l2 = (p[2] && p[3]) ? hex_val(p[4]) : -1;
                        int l3 = (p[2] && p[3] && p[4]) ? hex_val(p[5]) : -1;
                        if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                            uint32_t u2 = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                                u1 = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                                p += 6;
                            }
                        }
                    }
                    len = append_utf8(buf, cap, len, u1);
                    break;
                }
                default: buf[len++] = e; break;
            }
        } else {
            buf[len++] = (char)c;
        }
    }
    if (*p != '"') { free(buf); return NULL; }
    buf[len] = '\0';
    if (out_str) *out_str = buf;
    else free(buf);
    return p + 1;
}

static const char *skip_json_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') return parse_json_string(p, NULL);
    if (*p == '{' || *p == '[') {
        char open_c = *p, close_c = (*p == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = parse_json_string(p, NULL);
                if (!p) return NULL;
            } else {
                if (*p == open_c) depth++;
                else if (*p == close_c) depth--;
                p++;
            }
        }
        return depth == 0 ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p))
        p++;
    return p;
}

typedef struct {
    char *host;
    int port;
    char *security;     /* "ssl", "starttls", "none" */
    char *user;
    char *pass;
    char *from;
    char *from_name;
    char *to_raw;
    char *subject;
    char *body;
    char *proxy;
    char *ca_file;
    bool insecure;
    bool prefer_proxy;
    int timeout_sec;
} SmtpReq;

static void free_req(SmtpReq *r) {
    free(r->host); free(r->security); free(r->user); free(r->pass);
    free(r->from); free(r->from_name); free(r->to_raw);
    free(r->subject); free(r->body); free(r->proxy); free(r->ca_file);
}

static bool parse_req_json(const char *json, SmtpReq *r) {
    memset(r, 0, sizeof(*r));
    r->timeout_sec = 15;
    const char *p = skip_ws(json);
    if (*p != '{') return false;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == '}') return true;
        char *key = NULL;
        p = parse_json_string(p, &key);
        if (!p) return false;
        p = skip_ws(p);
        if (*p != ':') { free(key); return false; }
        p = skip_ws(p + 1);

        if (!strcmp(key, "host")) { free(r->host); p = parse_json_string(p, &r->host); }
        else if (!strcmp(key, "security")) { free(r->security); p = parse_json_string(p, &r->security); }
        else if (!strcmp(key, "user")) { free(r->user); p = parse_json_string(p, &r->user); }
        else if (!strcmp(key, "pass")) { free(r->pass); p = parse_json_string(p, &r->pass); }
        else if (!strcmp(key, "from")) { free(r->from); p = parse_json_string(p, &r->from); }
        else if (!strcmp(key, "from_name")) { free(r->from_name); p = parse_json_string(p, &r->from_name); }
        else if (!strcmp(key, "subject")) { free(r->subject); p = parse_json_string(p, &r->subject); }
        else if (!strcmp(key, "body")) { free(r->body); p = parse_json_string(p, &r->body); }
        else if (!strcmp(key, "proxy")) { free(r->proxy); p = parse_json_string(p, &r->proxy); }
        else if (!strcmp(key, "ca_file")) { free(r->ca_file); p = parse_json_string(p, &r->ca_file); }
        else if (!strcmp(key, "to")) {
            if (*p == '"') {
                free(r->to_raw);
                p = parse_json_string(p, &r->to_raw);
            } else if (*p == '[') {
                p++;
                size_t cap = 256, len = 0;
                char *acc = malloc(cap);
                if (!acc) { free(key); return false; }
                acc[0] = '\0';
                while (*p) {
                    p = skip_ws(p);
                    if (*p == ']') { p++; break; }
                    char *item = NULL;
                    p = parse_json_string(p, &item);
                    if (!p) { free(acc); free(key); return false; }
                    size_t ilen = strlen(item);
                    if (len + ilen + 4 >= cap) {
                        cap = (len + ilen + 4) * 2;
                        char *na = realloc(acc, cap);
                        if (!na) { free(item); free(acc); free(key); return false; }
                        acc = na;
                    }
                    if (len > 0) acc[len++] = ',';
                    memcpy(acc + len, item, ilen);
                    len += ilen;
                    acc[len] = '\0';
                    free(item);
                    p = skip_ws(p);
                    if (*p == ',') p++;
                }
                free(r->to_raw);
                r->to_raw = acc;
            } else {
                p = skip_json_value(p);
            }
        } else if (!strcmp(key, "port") || !strcmp(key, "timeout_sec")) {
            int val = 0;
            if (*p == '"') {
                char * tmp = NULL;
                p = parse_json_string(p, &tmp);
                if (tmp) { val = atoi(tmp); free(tmp); }
            } else {
                char *endp = NULL;
                val = (int)strtol(p, &endp, 10);
                p = endp;
            }
            if (!strcmp(key, "port")) r->port = val;
            else if (val > 0 && val <= 120) r->timeout_sec = val;
        } else if (!strcmp(key, "insecure") || !strcmp(key, "prefer_proxy")) {
            bool b = false;
            if (!strncmp(p, "true", 4)) { b = true; p += 4; }
            else if (!strncmp(p, "false", 5)) { b = false; p += 5; }
            else if (*p == '1') { b = true; p += 1; }
            else p = skip_json_value(p);
            if (!strcmp(key, "insecure")) r->insecure = b;
            else r->prefer_proxy = b;
        } else {
            p = skip_json_value(p);
        }
        free(key);
        if (!p) return false;
        p = skip_ws(p);
        if (*p == ',') p++;
        else if (*p != '}') return false;
    }
    return false;
}

/* -------------------- Base64 & RFC 2047 Helpers -------------------- */
static const char B64_TAB[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *b64_encode(const uint8_t *src, size_t len) {
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = malloc(out_len + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)src[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)src[i + 1]) << 8;
        if (i + 2 < len) v |= (uint32_t)src[i + 2];
        out[j++] = B64_TAB[(v >> 18) & 0x3F];
        out[j++] = B64_TAB[(v >> 12) & 0x3F];
        out[j++] = (i + 1 < len) ? B64_TAB[(v >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < len) ? B64_TAB[v & 0x3F] : '=';
    }
    out[j] = '\0';
    return out;
}

static bool is_pure_ascii_printable(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p > 0x7E) return false;
    }
    return true;
}

/* Encode arbitrary UTF-8 header text into RFC 2047 =?UTF-8?B?...?= chunks (<=45 bytes per chunk) */
static char *encode_rfc2047(const char *s) {
    if (!s || !*s) return strdup("");
    /* Clean CR/LF to prevent header injection */
    size_t slen = strlen(s);
    char *clean = malloc(slen + 1);
    if (!clean) return NULL;
    size_t clen = 0;
    for (size_t i = 0; i < slen; i++) {
        if (s[i] != '\r' && s[i] != '\n') clean[clen++] = s[i];
    }
    clean[clen] = '\0';

    if (is_pure_ascii_printable(clean) && !strstr(clean, "=?")) {
        return clean;
    }

    size_t cap = clen * 3 + 64, pos = 0;
    char *out = malloc(cap);
    if (!out) { free(clean); return NULL; }
    out[0] = '\0';

    size_t idx = 0;
    while (idx < clen) {
        size_t chunk = clen - idx;
        if (chunk > 45) {
            chunk = 45;
            while (chunk > 0 && ((unsigned char)clean[idx + chunk] & 0xC0) == 0x80)
                chunk--;
            if (chunk == 0) chunk = 45;
        }
        char *b64 = b64_encode((const uint8_t *)(clean + idx), chunk);
        if (!b64) { free(clean); free(out); return NULL; }
        int need = snprintf(NULL, 0, "%s=?UTF-8?B?%s?=", pos > 0 ? "\r\n " : "", b64);
        if (pos + (size_t)need + 2 >= cap) {
            cap = (pos + (size_t)need + 64) * 2;
            char *no = realloc(out, cap);
            if (!no) { free(b64); free(clean); free(out); return NULL; }
            out = no;
        }
        pos += (size_t)snprintf(out + pos, cap - pos, "%s=?UTF-8?B?%s?=", pos > 0 ? "\r\n " : "", b64);
        free(b64);
        idx += chunk;
    }
    free(clean);
    return out;
}

static bool sanitize_email_addr(const char *in, char *out, size_t out_sz) {
    if (!in) return false;
    const char *lt = strchr(in, '<');
    const char *gt = lt ? strchr(lt + 1, '>') : NULL;
    const char *start = lt && gt ? (lt + 1) : in;
    const char *end = lt && gt ? gt : (in + strlen(in));

    while (start < end && isspace((unsigned char)*start)) start++;
    while (end > start && isspace((unsigned char)end[-1])) end--;
    size_t n = (size_t)(end - start);
    if (n < 3 || n >= out_sz) return false;

    const char *at = NULL;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)start[i];
        if (c <= 0x20 || c >= 0x7F || c == '<' || c == '>' || c == '"' || c == '\\')
            return false;
        if (c == '@') {
            if (at || i == 0 || i + 1 == n) return false;
            at = start + i;
        }
        out[i] = (char)c;
    }
    if (!at || !strchr(at + 1, '.')) {
        /* Allow local hostname recipients in test/LAN mode if @ is present */
        if (!at) return false;
    }
    out[n] = '\0';
    return true;
}

/* -------------------- Network & TLS Connection -------------------- */
typedef struct {
    int fd;
    OsslApi ossl;
    bool ossl_ready;
    SSL_CTX *ctx;
    SSL *ssl;
    char rbuf[4096];
    size_t rlen;
    size_t rpos;
} SmtpConn;

static int tcp_connect_timeout(const char *host, int port, int timeout_ms, char *err, size_t err_sz) {
    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, err_sz, "DNS 解析失败 (%s): %s", host, gai_strerror(gai));
        return -1;
    }

    int sock = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            if (flags >= 0) fcntl(fd, F_SETFL, flags);
            sock = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    if (flags >= 0) fcntl(fd, F_SETFL, flags);
                    sock = fd;
                    break;
                }
                errno = so_err;
            } else if (pr == 0) {
                errno = ETIMEDOUT;
            }
        }
        close(fd);
    }
    freeaddrinfo(res);

    if (sock < 0) {
        snprintf(err, err_sz, "连接 SMTP 服务器 %s:%d 失败 (%s)", host, port, strerror(errno ? errno : ETIMEDOUT));
        return -1;
    }
    return sock;
}

static void set_fd_io_timeout(int fd, int timeout_sec) {
    struct timeval tv = { .tv_sec = timeout_sec > 0 ? timeout_sec : 12, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static bool parse_proxy_hostport(const char *proxy, char *phost, size_t phost_sz, int *pport) {
    if (!proxy || !*proxy) return false;
    const char *p = proxy;
    if (!strncasecmp(p, "http://", 7)) p += 7;
    else if (!strncasecmp(p, "https://", 8)) p += 8;
    const char *slash = strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    if (len == 0 || len >= phost_sz) return false;
    char tmp[256];
    if (len >= sizeof(tmp)) return false;
    memcpy(tmp, p, len);
    tmp[len] = '\0';
    char *colon = strrchr(tmp, ':');
    if (!colon) return false;
    *colon = '\0';
    int port = atoi(colon + 1);
    if (port <= 0 || port > 65535 || !tmp[0]) return false;
    size_t hlen = strlen(tmp);
    if (hlen == 0 || hlen >= phost_sz) return false;
    memcpy(phost, tmp, hlen + 1);
    *pport = port;
    return true;
}

static int connect_via_http_proxy(const char *proxy_url, const char *target_host, int target_port,
                                  int timeout_sec, char *err, size_t err_sz) {
    char phost[128];
    int pport = 0;
    if (!parse_proxy_hostport(proxy_url, phost, sizeof(phost), &pport)) {
        snprintf(err, err_sz, "无效的本地网关地址");
        return -1;
    }
    int fd = tcp_connect_timeout(phost, pport, 4000, err, err_sz);
    if (fd < 0) return -1;
    set_fd_io_timeout(fd, timeout_sec);

    char req[512];
    int n = snprintf(req, sizeof(req),
                     "CONNECT %s:%d HTTP/1.1\r\nHost: %s:%d\r\nProxy-Connection: Keep-Alive\r\n\r\n",
                     target_host, target_port, target_host, target_port);
    if (send(fd, req, (size_t)n, 0) != n) {
        close(fd);
        snprintf(err, err_sz, "网关 CONNECT 发送失败");
        return -1;
    }
    char resp[1024];
    size_t got = 0;
    while (got + 1 < sizeof(resp)) {
        ssize_t r = recv(fd, resp + got, sizeof(resp) - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
        resp[got] = '\0';
        if (strstr(resp, "\r\n\r\n") || strstr(resp, "\n\n")) break;
    }
    resp[got] = '\0';
    if (strncmp(resp, "HTTP/1.1 200", 12) != 0 && strncmp(resp, "HTTP/1.0 200", 12) != 0) {
        close(fd);
        snprintf(err, err_sz, "网关连接 %s:%d 失败", target_host, target_port);
        return -1;
    }
    return fd;
}

static bool conn_write_all(SmtpConn *c, const void *buf, size_t len, char *err, size_t err_sz) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t w = c->ssl
            ? (ssize_t)c->ossl.fn_write(c->ssl, p, (int)(rem > 16384 ? 16384 : rem))
            : send(c->fd, p, rem, 0);
        if (w <= 0) {
            snprintf(err, err_sz, "SMTP 发送数据中断");
            return false;
        }
        p += (size_t)w;
        rem -= (size_t)w;
    }
    return true;
}

static bool conn_read_line(SmtpConn *c, char *line, size_t line_sz, char *err, size_t err_sz) {
    size_t pos = 0;
    while (pos + 1 < line_sz) {
        if (c->rpos >= c->rlen) {
            c->rpos = 0;
            ssize_t r = c->ssl
                ? (ssize_t)c->ossl.fn_read(c->ssl, c->rbuf, (int)sizeof(c->rbuf))
                : recv(c->fd, c->rbuf, sizeof(c->rbuf), 0);
            if (r <= 0) {
                snprintf(err, err_sz, "读取 SMTP 服务器响应超时或连接断开");
                return false;
            }
            c->rlen = (size_t)r;
        }
        char ch = c->rbuf[c->rpos++];
        if (ch == '\r') continue;
        if (ch == '\n') {
            line[pos] = '\0';
            return true;
        }
        line[pos++] = ch;
    }
    line[pos] = '\0';
    return true;
}

typedef struct {
    bool auth_plain;
    bool auth_login;
    bool starttls;
} SmtpCaps;

static int smtp_read_reply(SmtpConn *c, char *last_msg, size_t msg_sz, SmtpCaps *caps, char *err, size_t err_sz) {
    char line[1024];
    int code = 0;
    if (last_msg && msg_sz > 0) last_msg[0] = '\0';
    for (int lines = 0; lines < 64; lines++) {
        if (!conn_read_line(c, line, sizeof(line), err, err_sz)) return -1;
        if (strlen(line) < 3 || !isdigit((unsigned char)line[0]) ||
            !isdigit((unsigned char)line[1]) || !isdigit((unsigned char)line[2])) {
            continue;
        }
        code = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
        char sep = line[3];
        const char *text = line[3] ? (line + 4) : "";
        if (last_msg && msg_sz > 0) {
            size_t tlen = strlen(text);
            if (tlen >= msg_sz) tlen = msg_sz - 1;
            memcpy(last_msg, text, tlen);
            last_msg[tlen] = '\0';
        }
        if (caps) {
            if (strncasecmp(text, "STARTTLS", 8) == 0) caps->starttls = true;
            if (strncasecmp(text, "AUTH ", 5) == 0 || strncasecmp(text, "AUTH=", 5) == 0) {
                if (strcasestr(text, "PLAIN")) caps->auth_plain = true;
                if (strcasestr(text, "LOGIN")) caps->auth_login = true;
            }
        }
        if (sep != '-') return code;
    }
    snprintf(err, err_sz, "SMTP 响应行数超限");
    return -1;
}

static bool is_ip_literal(const char *host) {
    unsigned char buf[16];
    return inet_pton(AF_INET, host, buf) == 1 || inet_pton(AF_INET6, host, buf) == 1;
}

static bool conn_upgrade_tls(SmtpConn *c, const char *host, const char *ca_file, bool insecure,
                             char *err, size_t err_sz) {
    if (!c->ossl_ready) {
        if (!ossl_load(&c->ossl, err, err_sz)) return false;
        c->ossl_ready = true;
    }
    const SSL_METHOD *meth = c->ossl.fn_method();
    c->ctx = meth ? c->ossl.fn_ctx_new(meth) : NULL;
    if (!c->ctx) {
        snprintf(err, err_sz, "初始化 TLS 上下文失败");
        return false;
    }

    if (insecure) {
        c->ossl.fn_ctx_set_verify(c->ctx, OSSL_VERIFY_NONE, NULL);
    } else {
        c->ossl.fn_ctx_set_verify(c->ctx, OSSL_VERIFY_PEER, NULL);
        c->ossl.fn_ctx_default_verify(c->ctx);
        if (ca_file && *ca_file) {
            c->ossl.fn_ctx_load_verify(c->ctx, ca_file, NULL);
        } else {
            if (access("/etc/ssl/certs/ca-certificates.crt", R_OK) == 0)
                c->ossl.fn_ctx_load_verify(c->ctx, "/etc/ssl/certs/ca-certificates.crt", NULL);
            else if (access("/etc/ssl/cert.pem", R_OK) == 0)
                c->ossl.fn_ctx_load_verify(c->ctx, "/etc/ssl/cert.pem", NULL);
        }
    }

    c->ssl = c->ossl.fn_new(c->ctx);
    if (!c->ssl) {
        snprintf(err, err_sz, "创建 TLS 会话失败");
        return false;
    }
    c->ossl.fn_set_fd(c->ssl, c->fd);
    if (host && *host && !is_ip_literal(host)) {
        c->ossl.fn_ctrl(c->ssl, OSSL_CTRL_SET_TLSEXT_HOST, OSSL_TLSEXT_NAMETYPE_HOST, (void *)host);
        if (!insecure) c->ossl.fn_set1_host(c->ssl, host);
    }

    /* Discard any buffered plaintext bytes prior to TLS handshake */
    c->rpos = c->rlen = 0;

    if (c->ossl.fn_connect(c->ssl) != 1) {
        unsigned long e = c->ossl.fn_err_get();
        long vr = c->ossl.fn_get_verify_result(c->ssl);
        if (!insecure && vr != 0) {
            snprintf(err, err_sz, "SMTP TLS 证书校验失败 (verify=%ld)，若为自签证书可开启跳过证书校验", vr);
        } else if (e) {
            char ebuf[160];
            c->ossl.fn_err_str(e, ebuf, sizeof(ebuf));
            snprintf(err, err_sz, "SMTP TLS 握手失败 (%s)", ebuf);
        } else {
            snprintf(err, err_sz, "SMTP TLS 握手失败（请确认端口与加密方式匹配：465 用 SSL/TLS，587 用 STARTTLS）");
        }
        return false;
    }
    return true;
}

static void conn_close(SmtpConn *c) {
    if (c->ssl) {
        c->ossl.fn_shutdown(c->ssl);
        c->ossl.fn_free(c->ssl);
        c->ssl = NULL;
    }
    if (c->ctx) {
        c->ossl.fn_ctx_free(c->ctx);
        c->ctx = NULL;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

static bool smtp_send_cmd(SmtpConn *c, const char *cmd_line, char *err, size_t err_sz) {
    return conn_write_all(c, cmd_line, strlen(cmd_line), err, err_sz) &&
           conn_write_all(c, "\r\n", 2, err, err_sz);
}

static int smtp_auth_plain(SmtpConn *c, const char *user, const char *pass,
                           char *reply, size_t reply_sz, char *err, size_t err_sz) {
    size_t ulen = strlen(user), plen = strlen(pass);
    size_t raw_len = 1 + ulen + 1 + plen;
    uint8_t *raw = malloc(raw_len);
    if (!raw) return -1;
    raw[0] = 0;
    memcpy(raw + 1, user, ulen);
    raw[1 + ulen] = 0;
    memcpy(raw + 2 + ulen, pass, plen);
    char *b64 = b64_encode(raw, raw_len);
    memset(raw, 0, raw_len);
    free(raw);
    if (!b64) return -1;

    size_t clen = strlen(b64) + 16;
    char *cmd = malloc(clen);
    if (!cmd) { free(b64); return -1; }
    snprintf(cmd, clen, "AUTH PLAIN %s", b64);
    free(b64);

    bool ok = smtp_send_cmd(c, cmd, err, err_sz);
    memset(cmd, 0, clen);
    free(cmd);
    if (!ok) return -1;
    return smtp_read_reply(c, reply, reply_sz, NULL, err, err_sz);
}

static int smtp_auth_login(SmtpConn *c, const char *user, const char *pass,
                           char *reply, size_t reply_sz, char *err, size_t err_sz) {
    if (!smtp_send_cmd(c, "AUTH LOGIN", err, err_sz)) return -1;
    int code = smtp_read_reply(c, reply, reply_sz, NULL, err, err_sz);
    if (code != 334) return code;

    char *ub64 = b64_encode((const uint8_t *)user, strlen(user));
    if (!ub64) return -1;
    bool ok = smtp_send_cmd(c, ub64, err, err_sz);
    free(ub64);
    if (!ok) return -1;
    code = smtp_read_reply(c, reply, reply_sz, NULL, err, err_sz);
    if (code != 334) return code;

    char *pb64 = b64_encode((const uint8_t *)pass, strlen(pass));
    if (!pb64) return -1;
    ok = smtp_send_cmd(c, pb64, err, err_sz);
    memset(pb64, 0, strlen(pb64));
    free(pb64);
    if (!ok) return -1;
    return smtp_read_reply(c, reply, reply_sz, NULL, err, err_sz);
}

static void format_rfc2822_date(char *out, size_t out_sz) {
    static const char *wdays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *mons[]  = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    time_t now = time(NULL);
    struct tm lt, gt;
    localtime_r(&now, &lt);
    gmtime_r(&now, &gt);

    long diff_min = (lt.tm_hour * 60 + lt.tm_min) - (gt.tm_hour * 60 + gt.tm_min);
    int day_diff = lt.tm_year - gt.tm_year;
    if (day_diff == 0) day_diff = lt.tm_yday - gt.tm_yday;
    diff_min += day_diff * 1440;
    char sign = '+';
    if (diff_min < 0) { sign = '-'; diff_min = -diff_min; }

    snprintf(out, out_sz, "%s, %02d %s %04d %02d:%02d:%02d %c%02ld%02ld",
             wdays[lt.tm_wday % 7], lt.tm_mday, mons[lt.tm_mon % 12], lt.tm_year + 1900,
             lt.tm_hour, lt.tm_min, lt.tm_sec, sign, diff_min / 60, diff_min % 60);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    FILE *fp = stdin;
    if (argc >= 2 && strcmp(argv[1], "-") != 0) {
        fp = fopen(argv[1], "rb");
        if (!fp) return emit_result(false, 0, "无法读取邮件请求文件");
    }

    size_t cap = 4096, len = 0;
    char *raw = malloc(cap);
    if (!raw) { if (fp != stdin) fclose(fp); return emit_result(false, 0, "内存不足"); }
    while (!feof(fp)) {
        if (len + 2048 >= cap) {
            if (cap >= MAX_INPUT_BYTES) break;
            cap *= 2;
            char *nr = realloc(raw, cap);
            if (!nr) { free(raw); if (fp != stdin) fclose(fp); return emit_result(false, 0, "内存不足"); }
            raw = nr;
        }
        size_t r = fread(raw + len, 1, cap - 1 - len, fp);
        len += r;
        if (r == 0) break;
    }
    raw[len] = '\0';
    if (fp != stdin) fclose(fp);

    SmtpReq req;
    if (!parse_req_json(raw, &req)) {
        memset(raw, 0, len);
        free(raw);
        free_req(&req);
        return emit_result(false, 0, "邮件请求 JSON 格式无效");
    }
    memset(raw, 0, len);
    free(raw);

    if (!req.host || !*req.host) {
        free_req(&req);
        return emit_result(false, 0, "未填写 SMTP 服务器地址");
    }

    const char *sec = (req.security && *req.security) ? req.security : "";
    bool use_implicit_ssl = false;
    bool use_starttls = false;
    if (!strcasecmp(sec, "ssl") || !strcasecmp(sec, "tls") || !strcasecmp(sec, "smtps")) {
        use_implicit_ssl = true;
    } else if (!strcasecmp(sec, "starttls")) {
        use_starttls = true;
    } else if (!strcasecmp(sec, "none") || !strcasecmp(sec, "plain")) {
        use_implicit_ssl = false;
        use_starttls = false;
    } else {
        if (req.port == 587) use_starttls = true;
        else if (req.port == 25) { use_implicit_ssl = false; use_starttls = false; }
        else use_implicit_ssl = true;
    }
    int port = req.port > 0 ? req.port : (use_implicit_ssl ? 465 : (use_starttls ? 587 : 25));

    const char *from_src = (req.from && *req.from) ? req.from : req.user;
    char from_addr[192];
    if (!sanitize_email_addr(from_src, from_addr, sizeof(from_addr))) {
        free_req(&req);
        return emit_result(false, 0, "发件人邮箱地址格式无效（例如 user@qq.com）");
    }

    char rcpts[MAX_RCPTS][192];
    int nrcpts = 0;
    if (req.to_raw && *req.to_raw) {
        char *dup = strdup(req.to_raw);
        if (dup) {
            char *save = NULL;
            for (char *tok = strtok_r(dup, ",; \t\r\n", &save);
                 tok && nrcpts < MAX_RCPTS;
                 tok = strtok_r(NULL, ",; \t\r\n", &save)) {
                if (!*tok) continue;
                if (!sanitize_email_addr(tok, rcpts[nrcpts], sizeof(rcpts[0]))) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "收件人邮箱格式无效: %.80s", tok);
                    free(dup);
                    free_req(&req);
                    return emit_result(false, 0, msg);
                }
                nrcpts++;
            }
            free(dup);
        }
    }
    if (nrcpts == 0) {
        free_req(&req);
        return emit_result(false, 0, "未填写有效的收件人邮箱地址");
    }

    SmtpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.fd = -1;
    char err[256] = {0};
    char reply[256] = {0};

    bool has_proxy = (req.proxy && *req.proxy);
    if (has_proxy && req.prefer_proxy) {
        conn.fd = connect_via_http_proxy(req.proxy, req.host, port, req.timeout_sec, err, sizeof(err));
        if (conn.fd < 0)
            conn.fd = tcp_connect_timeout(req.host, port, 6000, err, sizeof(err));
    } else {
        conn.fd = tcp_connect_timeout(req.host, port, 6000, err, sizeof(err));
        if (conn.fd < 0 && has_proxy)
            conn.fd = connect_via_http_proxy(req.proxy, req.host, port, req.timeout_sec, err, sizeof(err));
    }
    if (conn.fd < 0) {
        free_req(&req);
        return emit_result(false, 0, err[0] ? err : "无法连接 SMTP 服务器");
    }
    set_fd_io_timeout(conn.fd, req.timeout_sec);

    if (use_implicit_ssl) {
        if (!conn_upgrade_tls(&conn, req.host, req.ca_file, req.insecure, err, sizeof(err))) {
            conn_close(&conn);
            free_req(&req);
            return emit_result(false, 0, err);
        }
    }

    int code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
    if (code != 220) {
        char msg[320];
        snprintf(msg, sizeof(msg), "%s", err[0] ? err : (reply[0] ? reply : "SMTP 服务未就绪"));
        conn_close(&conn);
        free_req(&req);
        return emit_result(false, code > 0 ? code : 0, msg);
    }

    SmtpCaps caps = {0};
    if (!smtp_send_cmd(&conn, "EHLO u60pro.local", err, sizeof(err))) goto io_fail;
    code = smtp_read_reply(&conn, reply, sizeof(reply), &caps, err, sizeof(err));
    if (code != 250) {
        if (!smtp_send_cmd(&conn, "HELO u60pro.local", err, sizeof(err))) goto io_fail;
        code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
        if (code != 250) goto smtp_fail;
    }

    if (use_starttls) {
        if (!smtp_send_cmd(&conn, "STARTTLS", err, sizeof(err))) goto io_fail;
        code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
        if (code != 220) {
            snprintf(err, sizeof(err), "服务器不支持或拒绝 STARTTLS (%d %s)", code, reply);
            conn_close(&conn);
            free_req(&req);
            return emit_result(false, code > 0 ? code : 0, err);
        }
        if (!conn_upgrade_tls(&conn, req.host, req.ca_file, req.insecure, err, sizeof(err))) {
            conn_close(&conn);
            free_req(&req);
            return emit_result(false, 0, err);
        }
        memset(&caps, 0, sizeof(caps));
        if (!smtp_send_cmd(&conn, "EHLO u60pro.local", err, sizeof(err))) goto io_fail;
        code = smtp_read_reply(&conn, reply, sizeof(reply), &caps, err, sizeof(err));
        if (code != 250) goto smtp_fail;
    }

    if (req.user && *req.user) {
        const char *pw = req.pass ? req.pass : "";
        if (caps.auth_login && !caps.auth_plain) {
            code = smtp_auth_login(&conn, req.user, pw, reply, sizeof(reply), err, sizeof(err));
        } else {
            code = smtp_auth_plain(&conn, req.user, pw, reply, sizeof(reply), err, sizeof(err));
            /* Only fall back to AUTH LOGIN if server rejected the PLAIN mechanism itself (500/502/504).
             * Never retry on 535 (wrong credentials), as servers like smtp.qq.com close the socket after 535. */
            if (code == 500 || code == 502 || code == 504) {
                char prev_reply[256];
                int prev_code = code;
                snprintf(prev_reply, sizeof(prev_reply), "%s", reply);
                code = smtp_auth_login(&conn, req.user, pw, reply, sizeof(reply), err, sizeof(err));
                if (code < 0) {
                    code = prev_code;
                    snprintf(reply, sizeof(reply), "%s", prev_reply);
                }
            }
        }
        if (code < 0) goto io_fail;
        if (code != 235) {
            char msg[384];
            snprintf(msg, sizeof(msg), "SMTP 认证失败 (%d %.220s)：请检查邮箱账号或 SMTP 授权码", code, reply);
            conn_close(&conn);
            free_req(&req);
            return emit_result(false, code, msg);
        }
    }

    char cmd_buf[320];
    snprintf(cmd_buf, sizeof(cmd_buf), "MAIL FROM:<%.250s>", from_addr);
    if (!smtp_send_cmd(&conn, cmd_buf, err, sizeof(err))) goto io_fail;
    code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
    if (code != 250) {
        char msg[384];
        snprintf(msg, sizeof(msg), "发件人地址被拒绝 (%d %.220s)：发件邮箱通常需与登录账号一致", code, reply);
        conn_close(&conn);
        free_req(&req);
        return emit_result(false, code > 0 ? code : 0, msg);
    }

    int accepted_rcpts = 0;
    for (int i = 0; i < nrcpts; i++) {
        snprintf(cmd_buf, sizeof(cmd_buf), "RCPT TO:<%.250s>", rcpts[i]);
        if (!smtp_send_cmd(&conn, cmd_buf, err, sizeof(err))) goto io_fail;
        code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
        if (code == 250 || code == 251) accepted_rcpts++;
    }
    if (accepted_rcpts == 0) {
        char msg[360];
        snprintf(msg, sizeof(msg), "收件人地址被拒绝 (%d %s)", code, reply);
        conn_close(&conn);
        free_req(&req);
        return emit_result(false, code > 0 ? code : 0, msg);
    }

    if (!smtp_send_cmd(&conn, "DATA", err, sizeof(err))) goto io_fail;
    code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
    if (code != 354) goto smtp_fail;

    /* Format RFC 5322 + MIME message */
    char date_hdr[96];
    format_rfc2822_date(date_hdr, sizeof(date_hdr));
    const char *at_dom = strchr(from_addr, '@');
    const char *msg_dom = (at_dom && at_dom[1]) ? (at_dom + 1) : "u60pro.local";
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    char *enc_from_name = encode_rfc2047((req.from_name && *req.from_name) ? req.from_name : "U60 Pro");
    char *enc_subj = encode_rfc2047((req.subject && *req.subject) ? req.subject : "U60 Pro 消息通知");
    const char *body_txt = req.body ? req.body : "";
    char *body_b64 = b64_encode((const uint8_t *)body_txt, strlen(body_txt));
    if (!enc_from_name || !enc_subj || !body_b64) {
        free(enc_from_name); free(enc_subj); free(body_b64);
        snprintf(err, sizeof(err), "编码邮件内容失败");
        goto io_fail;
    }

    char to_hdr[MAX_RCPTS * 196];
    size_t tpos = 0;
    for (int i = 0; i < nrcpts; i++) {
        tpos += (size_t)snprintf(to_hdr + tpos, sizeof(to_hdr) - tpos, "%s<%s>", i > 0 ? ", " : "", rcpts[i]);
    }

    char hdr_buf[4096];
    int hlen = snprintf(hdr_buf, sizeof(hdr_buf),
        "Date: %s\r\n"
        "From: %s <%s>\r\n"
        "To: %s\r\n"
        "Subject: %s\r\n"
        "Message-ID: <%lld.%09ld.%d@%s>\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: text/plain; charset=UTF-8\r\n"
        "Content-Transfer-Encoding: base64\r\n"
        "X-Mailer: Mwrt-U60Pro\r\n"
        "\r\n",
        date_hdr, enc_from_name, from_addr, to_hdr, enc_subj,
        (long long)ts.tv_sec, ts.tv_nsec, (int)getpid(), msg_dom);
    free(enc_from_name);
    free(enc_subj);

    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr_buf) ||
        !conn_write_all(&conn, hdr_buf, (size_t)hlen, err, sizeof(err))) {
        free(body_b64);
        goto io_fail;
    }

    /* Stream Base64 body in 76-char RFC 2045 lines */
    size_t blen = strlen(body_b64);
    for (size_t off = 0; off < blen; off += 76) {
        size_t chunk = (blen - off > 76) ? 76 : (blen - off);
        if (!conn_write_all(&conn, body_b64 + off, chunk, err, sizeof(err)) ||
            !conn_write_all(&conn, "\r\n", 2, err, sizeof(err))) {
            free(body_b64);
            goto io_fail;
        }
    }
    free(body_b64);

    if (!conn_write_all(&conn, "\r\n.\r\n", 5, err, sizeof(err))) goto io_fail;
    code = smtp_read_reply(&conn, reply, sizeof(reply), NULL, err, sizeof(err));
    if (code != 250) goto smtp_fail;

    (void)smtp_send_cmd(&conn, "QUIT", err, sizeof(err));
    conn_close(&conn);
    free_req(&req);
    return emit_result(true, 250, "pushed");

smtp_fail: {
    char msg[360];
    snprintf(msg, sizeof(msg), "SMTP 错误 (%d %s)", code, reply[0] ? reply : err);
    conn_close(&conn);
    free_req(&req);
    return emit_result(false, code > 0 ? code : 0, msg);
}
io_fail:
    conn_close(&conn);
    free_req(&req);
    return emit_result(false, 0, err[0] ? err : "SMTP 通信中断");
}
