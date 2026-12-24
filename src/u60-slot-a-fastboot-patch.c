// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-slot-a-fastboot-patch.c
 *
 * Self-contained, zero-dependency ARM64 boot partition verifier, flasher, and
 * Slot A pre-kernel GPIO 93 -> Fastboot anti-brick stub installer for U60 Pro (MU5250).
 *
 * Usage:
 *   u60-slot-a-fastboot-patch patch-slot-a <boot_a_dev> <backup_gz_path>
 *   u60-slot-a-fastboot-patch flash-boot   <signed_boot_img> <boot_b_dev>
 *   u60-slot-a-fastboot-patch restore-slot-a <backup_gz_path> <boot_a_dev>
 *   u60-slot-a-fastboot-patch test-patch   <in_boot_img> <out_boot_img>
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__) && !defined(BLKFLSBUF)
#define BLKFLSBUF _IO(0x12, 97)
#endif

#define STUB_PAGE_BEFORE_INITEND 0x1000U
#define MAX_BOOT_PART_BYTES      73400320ULL

/* --- Pure C FIPS 180-4 SHA-256 --- */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t  buf[64];
    size_t   blen;
} sha256_ctx_t;

static const uint32_t K256[64] = {
    0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
    0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
    0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
    0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
    0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
    0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
    0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
    0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
};

static inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) | ((uint32_t)b[i*4+2] << 8) | b[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e,6) ^ rotr32(e,11) ^ rotr32(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
        uint32_t S0 = rotr32(a,2) ^ rotr32(a,13) ^ rotr32(a,22);
        uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
        uint32_t t2 = S0 + maj;
        hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
    }
    h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}

static void sha256_init(sha256_ctx_t *c) {
    c->h[0]=0x6a09e667U; c->h[1]=0xbb67ae85U; c->h[2]=0x3c6ef372U; c->h[3]=0xa54ff53aU;
    c->h[4]=0x510e527fU; c->h[5]=0x9b05688cU; c->h[6]=0x1f83d9abU; c->h[7]=0x5be0cd19U;
    c->bits = 0; c->blen = 0;
}

static void sha256_update(sha256_ctx_t *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->bits += (uint64_t)len * 8ULL;
    while (len > 0) {
        size_t take = 64 - c->blen;
        if (take > len) take = len;
        memcpy(c->buf + c->blen, p, take);
        c->blen += take; p += take; len -= take;
        if (c->blen == 64) { sha256_block(c->h, c->buf); c->blen = 0; }
    }
}

static void sha256_final(sha256_ctx_t *c, uint8_t out[32]) {
    c->buf[c->blen++] = 0x80;
    if (c->blen > 56) {
        memset(c->buf + c->blen, 0, 64 - c->blen);
        sha256_block(c->h, c->buf);
        c->blen = 0;
    }
    memset(c->buf + c->blen, 0, 56 - c->blen);
    for (int i = 0; i < 8; i++) c->buf[56 + i] = (uint8_t)(c->bits >> (56 - i * 8));
    sha256_block(c->h, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->h[i] >> 24);
        out[i*4+1] = (uint8_t)(c->h[i] >> 16);
        out[i*4+2] = (uint8_t)(c->h[i] >> 8);
        out[i*4+3] = (uint8_t)(c->h[i]);
    }
}

static void sha256_mem(const void *data, size_t len, uint8_t out[32]) {
    sha256_ctx_t c;
    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

static void hex_encode32(const uint8_t in[32], char out[65]) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[i*2] = hx[in[i] >> 4]; out[i*2+1] = hx[in[i] & 0xf]; }
    out[64] = 0;
}

/* --- 2048-bit Montgomery RSA (Qualcomm AVB_LE reference key vble-qti.key) --- */
static const uint64_t RSA_N[32] = { 0x63677c2de1d3f121ULL, 0xfe7441c87d771d8bULL, 0x978ed39d0a784b31ULL, 0x47bae75edd335ad9ULL, 0x8d38f66f3e326f61ULL, 0x6de72028be506804ULL, 0x62abb65356aa8e17ULL, 0x04939154d254da5eULL, 0x728e14224f1ad832ULL, 0xf5c868c5cb896ea0ULL, 0xb2a02fa7f42b9c4dULL, 0x797c7f19e9af7534ULL, 0xdc651b1cbf66f3daULL, 0x33fc7c5f9b9c914fULL, 0x6e1a6dd98b197379ULL, 0xdb03d848dd381bc6ULL, 0xfc0b9889ba2cfcadULL, 0x5b0cffc1b1a817b4ULL, 0xde76a1acc882f715ULL, 0x5ce77cc0256f22e2ULL, 0x989a410046456c05ULL, 0x58db5d8604e145f2ULL, 0x8f6facfc2f1ffc20ULL, 0x3e3f3b5f6d78a3ebULL, 0xbade4c1b54def006ULL, 0xa255b2845caac93fULL, 0x4ba9cfee818ca457ULL, 0x7048755800825043ULL, 0xb45348314211cd83ULL, 0x788bbd30bda1bfdcULL, 0xfcb04a7a0f1a5e40ULL, 0xa6c648e4f68b422aULL };
static const uint64_t RSA_R2[32] = { 0xb2775cb65b307f8eULL, 0x5c6914534e5822b4ULL, 0x8d2c74f2463b9719ULL, 0xe4180e69d129ba3aULL, 0xfd8656d0c6e63519ULL, 0xae8a70726a46e7a5ULL, 0x44f87b07a15e5f8cULL, 0x8d69fe2cc5069f19ULL, 0x9b5b9c81f36fcad5ULL, 0xbc01a01dbe1bc41dULL, 0x73a71f84ab3ad281ULL, 0x1ede2d354e83676dULL, 0x3ee97aa589e9b754ULL, 0xdda15bbf21998213ULL, 0x6521b09961ffaaabULL, 0x7eeda73d9a46ddb0ULL, 0xffb1dded90c10799ULL, 0xe5b9c8916deaf7ecULL, 0xd19640780f6ca679ULL, 0x4af5c43549430b2fULL, 0x3284039ae8a99893ULL, 0x458bfa133d2f6b81ULL, 0x44044aab9a318311ULL, 0x9b916448557345dcULL, 0xd92322ef1d31b600ULL, 0x83781ffacf01ccfcULL, 0xf05b900f1c02704fULL, 0x5e87b00314fe7f9aULL, 0xb9eef816babcb370ULL, 0xee1e25080efdde14ULL, 0x2e2f64be54385a73ULL, 0x71aba5839eea9336ULL };
static const uint64_t RSA_N0_INV = 0x32022e5df0932d1fULL;
static const uint8_t  RSA_D_BE[256] = {
    0x3e, 0x38, 0xae, 0x4b, 0x96, 0x5c, 0x40, 0x74, 0x8f, 0x50, 0x2a, 0x89, 0x3d, 0x87, 0x45, 0xf0,
    0xe1, 0xc8, 0xa8, 0xee, 0x3d, 0x61, 0xd2, 0x96, 0x42, 0x44, 0xec, 0x23, 0x4c, 0x96, 0x1d, 0xc9,
    0xd3, 0x23, 0x85, 0x7c, 0x2e, 0xbc, 0x6f, 0xbb, 0x9b, 0xc8, 0x20, 0x46, 0xc8, 0xd8, 0xb3, 0x1b,
    0xea, 0xf9, 0xf4, 0x1f, 0x83, 0xff, 0x48, 0x14, 0x59, 0xe0, 0xc4, 0x1e, 0x52, 0x5c, 0xd6, 0xca,
    0x4d, 0x81, 0x03, 0xe2, 0xc7, 0x92, 0x01, 0xfe, 0x49, 0xc6, 0x8d, 0x90, 0x8c, 0xf8, 0x6e, 0xf5,
    0x96, 0x91, 0x49, 0x64, 0x4d, 0xff, 0xca, 0x3c, 0x07, 0x89, 0x4d, 0x85, 0x0f, 0xb2, 0xa8, 0xe9,
    0x9b, 0x4e, 0xd6, 0x71, 0x4d, 0xc6, 0x18, 0x0a, 0xf2, 0x9a, 0xea, 0x18, 0xef, 0xba, 0x44, 0xfb,
    0x17, 0xbc, 0x52, 0xd3, 0x6e, 0x37, 0xdb, 0x98, 0x6f, 0x8c, 0xd7, 0xfd, 0x52, 0x93, 0xa4, 0x35,
    0x92, 0xd8, 0x28, 0x6e, 0x95, 0xff, 0xf0, 0x59, 0x0b, 0xf7, 0x72, 0x49, 0xef, 0x86, 0xd9, 0x5f,
    0xc4, 0xe2, 0xc4, 0x71, 0x55, 0x0e, 0xa5, 0x3a, 0x03, 0x5d, 0x52, 0x9f, 0x84, 0x1e, 0x47, 0xf8,
    0x7b, 0xa2, 0x6d, 0x08, 0xe6, 0xe6, 0xa3, 0xb8, 0xee, 0x0d, 0x06, 0xda, 0xbe, 0xa1, 0x26, 0x25,
    0x69, 0x32, 0x78, 0xff, 0xb5, 0x49, 0x4b, 0xd7, 0x47, 0x79, 0xed, 0xe1, 0xe8, 0x40, 0xd9, 0x24,
    0xda, 0x8a, 0x53, 0xf4, 0x1a, 0xe5, 0xfb, 0x3c, 0xc8, 0x01, 0x93, 0x91, 0xd1, 0xb4, 0xf9, 0x33,
    0xba, 0x9d, 0x11, 0x7c, 0xdf, 0x17, 0xf3, 0x81, 0x9b, 0xfd, 0x66, 0x8f, 0xec, 0x93, 0x6f, 0x4c,
    0x3c, 0x59, 0xf3, 0x3c, 0x34, 0x91, 0x15, 0xe7, 0xd0, 0x6d, 0x8b, 0xed, 0x67, 0xb3, 0x83, 0xca,
    0x33, 0x45, 0xdf, 0x7d, 0x7e, 0x31, 0x8a, 0x9f, 0x99, 0xad, 0x1a, 0xcd, 0x61, 0xae, 0x7e, 0x8d
};

/* Pre-assembled 552-byte PIC ARM64 pre-kernel GPIO 93 -> Fastboot rescue stub */
static const uint8_t STUB_BODY[552] = {
    0x49, 0x42, 0x38, 0xd5, 0x3f, 0x21, 0x00, 0xf1, 0x60, 0x00, 0x00, 0x54, 0x09, 0x10, 0x38, 0xd5,
    0x02, 0x00, 0x00, 0x14, 0x09, 0x10, 0x3c, 0xd5, 0x89, 0x10, 0x00, 0x37, 0x0a, 0x00, 0x9a, 0x52,
    0xaa, 0xe2, 0xa1, 0x72, 0x4b, 0x01, 0x40, 0xb9, 0x69, 0x25, 0x00, 0x12, 0x3f, 0x0d, 0x00, 0x71,
    0x40, 0x01, 0x00, 0x54, 0x69, 0x55, 0x16, 0x12, 0x29, 0x05, 0x00, 0x32, 0x49, 0x01, 0x00, 0xb9,
    0x9f, 0x3f, 0x03, 0xd5, 0x29, 0xe0, 0x3b, 0xd5, 0x29, 0x01, 0x08, 0x91, 0x28, 0xe0, 0x3b, 0xd5,
    0x1f, 0x01, 0x09, 0xeb, 0xc3, 0xff, 0xff, 0x54, 0x4c, 0x05, 0x40, 0xb9, 0x6c, 0x0e, 0x00, 0x37,
    0x08, 0xe0, 0x3b, 0xd5, 0x68, 0x00, 0x00, 0xb5, 0x08, 0x60, 0x89, 0x52, 0x88, 0x24, 0xa0, 0x72,
    0x08, 0xfd, 0x46, 0xd3, 0x0f, 0x00, 0x80, 0x52, 0x29, 0xe0, 0x3b, 0xd5, 0x29, 0x01, 0x08, 0x8b,
    0x26, 0xe0, 0x3b, 0xd5, 0xdf, 0x00, 0x09, 0xeb, 0xc3, 0xff, 0xff, 0x54, 0x4c, 0x05, 0x40, 0xb9,
    0xcc, 0x0c, 0x00, 0x37, 0xef, 0x05, 0x00, 0x11, 0xff, 0x35, 0x00, 0x71, 0xe3, 0xfe, 0xff, 0x54,
    0xee, 0xff, 0x9f, 0x52, 0xf0, 0xff, 0x9f, 0x52, 0x0d, 0x00, 0x80, 0x52, 0x0d, 0x88, 0xa1, 0x72,
    0xa9, 0x01, 0x40, 0xb9, 0x29, 0x7d, 0x1c, 0x53, 0x3f, 0x1d, 0x00, 0x71, 0x21, 0x07, 0x00, 0x54,
    0xa8, 0x05, 0x40, 0xb9, 0x08, 0x29, 0x00, 0x12, 0x1f, 0x01, 0x10, 0x71, 0x09, 0x80, 0x80, 0x52,
    0x28, 0x81, 0x88, 0x1a, 0xa6, 0x09, 0x40, 0x91, 0x07, 0x00, 0x9a, 0x52, 0x47, 0x88, 0xa1, 0x72,
    0x0f, 0x00, 0x80, 0x52, 0xff, 0x01, 0x08, 0x6b, 0xc2, 0x05, 0x00, 0x54, 0xc9, 0x78, 0x6f, 0xb8,
    0x29, 0x4d, 0x08, 0x53, 0x3f, 0xc5, 0x01, 0x71, 0xc1, 0x00, 0x00, 0x54, 0xe9, 0x78, 0x6f, 0xb8,
    0x3f, 0x09, 0x00, 0x72, 0x61, 0x00, 0x00, 0x54, 0xee, 0x03, 0x0f, 0x2a, 0x03, 0x00, 0x00, 0x14,
    0xef, 0x05, 0x00, 0x11, 0xf4, 0xff, 0xff, 0x17, 0x06, 0x00, 0x80, 0x52, 0x86, 0x88, 0xa1, 0x72,
    0xc6, 0x14, 0x0e, 0x8b, 0x09, 0x90, 0x80, 0x52, 0x09, 0x00, 0xa1, 0x72, 0xc9, 0x00, 0x00, 0xb9,
    0x9f, 0x3f, 0x03, 0xd5, 0x28, 0x00, 0xa0, 0x52, 0xc9, 0x08, 0x40, 0xb9, 0x89, 0x00, 0x00, 0x37,
    0x08, 0x05, 0x00, 0x71, 0xa1, 0xff, 0xff, 0x54, 0x05, 0x00, 0x00, 0x14, 0x3f, 0x09, 0x1f, 0x72,
    0x61, 0x00, 0x00, 0x54, 0xd0, 0x18, 0x40, 0xb9, 0x10, 0x1e, 0x00, 0x12, 0x06, 0x00, 0x80, 0x52,
    0x06, 0x8a, 0xa1, 0x72, 0xc6, 0x30, 0x0e, 0x8b, 0x09, 0x02, 0x00, 0x12, 0x1f, 0xfe, 0x03, 0x71,
    0xe9, 0x83, 0x89, 0x1a, 0x29, 0x01, 0x1e, 0x32, 0xc9, 0x10, 0x00, 0xb9, 0x9f, 0x3f, 0x03, 0xd5,
    0x09, 0x90, 0x80, 0x52, 0xc9, 0x00, 0x00, 0xb9, 0x9f, 0x3f, 0x03, 0xd5, 0x28, 0x00, 0xa0, 0x52,
    0xc9, 0x08, 0x40, 0xb9, 0x69, 0x00, 0x00, 0x37, 0x08, 0x05, 0x00, 0x71, 0xa1, 0xff, 0xff, 0x54,
    0x20, 0xa0, 0x80, 0x52, 0x00, 0x40, 0xb8, 0x72, 0x21, 0x00, 0x80, 0xd2, 0x02, 0x00, 0x86, 0x52,
    0xa2, 0x3f, 0xa0, 0x72, 0xe6, 0x03, 0x1f, 0xaa, 0x03, 0x00, 0x00, 0xd4, 0x60, 0x00, 0x00, 0xb5,
    0x23, 0xf4, 0x7a, 0x92, 0x02, 0x00, 0x00, 0x14, 0xe3, 0x03, 0x1f, 0xaa, 0x40, 0xa0, 0x80, 0x52,
    0x00, 0x40, 0xb8, 0x72, 0x41, 0x00, 0x80, 0xd2, 0x02, 0x00, 0x86, 0x52, 0xa2, 0x3f, 0xa0, 0x72,
    0xe6, 0x03, 0x1f, 0xaa, 0x03, 0x00, 0x00, 0xd4, 0x00, 0x01, 0x80, 0x52, 0x00, 0xc0, 0xb0, 0x72,
    0x81, 0xbb, 0x80, 0x52, 0x02, 0xfa, 0x80, 0x52, 0x03, 0x00, 0x00, 0xd4, 0xe0, 0x00, 0x80, 0x52,
    0x00, 0xc0, 0xb0, 0x72, 0x01, 0x00, 0x80, 0x52, 0x03, 0x00, 0x00, 0xd4, 0x9f, 0x3f, 0x03, 0xd5,
    0xdf, 0x3f, 0x03, 0xd5, 0x20, 0x01, 0x80, 0x52, 0x00, 0x80, 0xb0, 0x72, 0x03, 0x00, 0x00, 0xd4,
    0x7f, 0x20, 0x03, 0xd5, 0xff, 0xff, 0xff, 0x17
};

static int cmp2048(const uint64_t a[32], const uint64_t b[32]) {
    for (int i = 31; i >= 0; i--) {
        if (a[i] != b[i]) return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static void sub2048(uint64_t a[32], const uint64_t b[32]) {
    unsigned __int128 borrow = 0;
    for (int i = 0; i < 32; i++) {
        unsigned __int128 ai = a[i];
        unsigned __int128 bi = (unsigned __int128)b[i] + borrow;
        a[i] = (uint64_t)(ai - bi);
        borrow = (ai < bi) ? 1 : 0;
    }
}

static void mont_mul(uint64_t out[32], const uint64_t a[32], const uint64_t b[32]) {
    uint64_t t[34];
    memset(t, 0, sizeof(t));
    for (int i = 0; i < 32; i++) {
        unsigned __int128 carry = 0;
        for (int j = 0; j < 32; j++) {
            unsigned __int128 p = (unsigned __int128)a[i] * b[j] + t[j] + carry;
            t[j] = (uint64_t)p;
            carry = p >> 64;
        }
        unsigned __int128 s = (unsigned __int128)t[32] + carry;
        t[32] = (uint64_t)s;
        t[33] = (uint64_t)(s >> 64);

        uint64_t m = t[0] * RSA_N0_INV;
        carry = ((unsigned __int128)m * RSA_N[0] + t[0]) >> 64;
        for (int j = 1; j < 32; j++) {
            unsigned __int128 p = (unsigned __int128)m * RSA_N[j] + t[j] + carry;
            t[j - 1] = (uint64_t)p;
            carry = p >> 64;
        }
        s = (unsigned __int128)t[32] + carry;
        t[31] = (uint64_t)s;
        t[32] = t[33] + (uint64_t)(s >> 64);
        t[33] = 0;
    }
    memcpy(out, t, 32 * sizeof(uint64_t));
    if (t[32] || cmp2048(out, RSA_N) >= 0) sub2048(out, RSA_N);
}

static void bytes_be_to_limbs(const uint8_t in[256], uint64_t out[32]) {
    for (int i = 0; i < 32; i++) {
        uint64_t v = 0;
        const uint8_t *p = in + (31 - i) * 8;
        for (int k = 0; k < 8; k++) v = (v << 8) | p[k];
        out[i] = v;
    }
}

static void limbs_to_bytes_be(const uint64_t in[32], uint8_t out[256]) {
    for (int i = 0; i < 32; i++) {
        uint64_t v = in[31 - i];
        for (int k = 7; k >= 0; k--) { out[i*8 + k] = (uint8_t)(v & 0xff); v >>= 8; }
    }
}

static void build_pkcs1_sha256_em(const uint8_t digest[32], uint8_t em[256]) {
    static const uint8_t pfx[19] = {
        0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20
    };
    em[0] = 0x00;
    em[1] = 0x01;
    memset(em + 2, 0xff, 256 - 3 - 19 - 32);
    em[256 - 19 - 32 - 1] = 0x00;
    memcpy(em + 256 - 19 - 32, pfx, 19);
    memcpy(em + 256 - 32, digest, 32);
}

static bool rsa_verify_avble(const uint8_t *body, size_t body_len, const uint8_t sig[256]) {
    uint8_t digest[32], expected_em[256], actual_em[256];
    sha256_mem(body, body_len, digest);
    build_pkcs1_sha256_em(digest, expected_em);

    uint64_t s[32], sm[32], acc[32], one[32];
    bytes_be_to_limbs(sig, s);
    if (cmp2048(s, RSA_N) >= 0) return false;
    memset(one, 0, sizeof(one)); one[0] = 1;
    mont_mul(sm, s, RSA_R2);
    memcpy(acc, sm, sizeof(acc));
    for (int i = 0; i < 16; i++) mont_mul(acc, acc, acc); /* s^65536 */
    mont_mul(acc, acc, sm);                               /* s^65537 */
    mont_mul(acc, acc, one);
    limbs_to_bytes_be(acc, actual_em);
    return memcmp(actual_em, expected_em, 256) == 0;
}

static bool rsa_sign_avble(const uint8_t *body, size_t body_len, uint8_t sig_out[256]) {
    uint8_t digest[32], em[256];
    sha256_mem(body, body_len, digest);
    build_pkcs1_sha256_em(digest, em);

    uint64_t m[32], mm[32], acc[32], one[32];
    bytes_be_to_limbs(em, m);
    memset(one, 0, sizeof(one)); one[0] = 1;
    mont_mul(mm, m, RSA_R2);
    mont_mul(acc, one, RSA_R2); /* Montgomery 1 */

    for (int byte_i = 0; byte_i < 256; byte_i++) {
        uint8_t b = RSA_D_BE[byte_i];
        for (int bit = 7; bit >= 0; bit--) {
            mont_mul(acc, acc, acc);
            if ((b >> bit) & 1) mont_mul(acc, acc, mm);
        }
    }
    mont_mul(acc, acc, one);
    limbs_to_bytes_be(acc, sig_out);
    return rsa_verify_avble(body, body_len, sig_out);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline size_t align_up(size_t v, size_t p) { return ((v + p - 1) / p) * p; }

static bool parse_boot_sizes(const uint8_t hdr[4096], size_t *out_pgsz, size_t *out_ksz,
                             size_t *out_body_sz, size_t *out_signed_sz) {
    if (memcmp(hdr, "ANDROID!", 8) != 0) return false;
    uint32_t ksz = get_le32(hdr + 8);
    uint32_t rsz = get_le32(hdr + 16);
    uint32_t ssz = get_le32(hdr + 24);
    uint32_t pgsz = get_le32(hdr + 36);
    uint32_t rdtbo_sz = get_le32(hdr + 1632);
    uint32_t dtb_sz = get_le32(hdr + 1648);
    if (pgsz != 4096 || ksz < 0x100000 || ksz > 68 * 1024 * 1024) return false;
    size_t body = pgsz + align_up(ksz, pgsz) + align_up(rsz, pgsz) +
                  align_up(ssz, pgsz) + align_up(rdtbo_sz, pgsz) + align_up(dtb_sz, pgsz);
    if (body + pgsz > MAX_BOOT_PART_BYTES) return false;
    *out_pgsz = pgsz;
    *out_ksz = ksz;
    *out_body_sz = body;
    *out_signed_sz = body + pgsz;
    return true;
}

static bool read_boot_image_fd(int fd, uint8_t *img, size_t body_sz, size_t signed_sz) {
    memset(img, 0, signed_sz);
    if (lseek(fd, 0, SEEK_SET) < 0) return false;
    size_t off = 0;
    while (off < signed_sz) {
        ssize_t n = read(fd, img + off, signed_sz - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    if (off < body_sz + 256U) return false;
    for (size_t i = body_sz + 256U; i < off; i++) {
        if (img[i] != 0) return false;
    }
    return true;
}
static bool read_exact(int fd, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static bool write_exact(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static bool write_and_verify_partition(const char *part_path, const uint8_t *img, size_t signed_sz, char sha_hex[65]) {
    uint8_t exp_sha[32];
    sha256_mem(img, signed_sz, exp_sha);
    hex_encode32(exp_sha, sha_hex);

    int fd = open(part_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;

    off_t part_sz = lseek(fd, 0, SEEK_END);
    if (part_sz < (off_t)signed_sz) { close(fd); return false; }
    if (lseek(fd, 0, SEEK_SET) < 0) { close(fd); return false; }
    if (!write_exact(fd, img, signed_sz)) { close(fd); return false; }

    size_t rem = (size_t)part_sz - signed_sz;
    if (rem > 0) {
        uint8_t zbuf[65536];
        memset(zbuf, 0, sizeof(zbuf));
        while (rem > 0) {
            size_t chunk = rem > sizeof(zbuf) ? sizeof(zbuf) : rem;
            if (!write_exact(fd, zbuf, chunk)) { close(fd); return false; }
            rem -= chunk;
        }
    }
    if (fsync(fd) != 0) { close(fd); return false; }
#ifdef BLKFLSBUF
    (void)ioctl(fd, BLKFLSBUF, 0);
#endif
    close(fd);

    int rfd = open(part_path, O_RDONLY | O_CLOEXEC);
    if (rfd < 0) return false;
    sha256_ctx_t sc;
    sha256_init(&sc);
    uint8_t rbuf[65536];
    size_t left = signed_sz;
    while (left > 0) {
        size_t chunk = left > sizeof(rbuf) ? sizeof(rbuf) : left;
        if (!read_exact(rfd, rbuf, chunk)) { close(rfd); return false; }
        sha256_update(&sc, rbuf, chunk);
        left -= chunk;
    }
    uint8_t got_sha[32];
    sha256_final(&sc, got_sha);
    if (memcmp(exp_sha, got_sha, 32) != 0) { close(rfd); return false; }

    size_t zleft = (size_t)part_sz - signed_sz;
    while (zleft > 0) {
        size_t chunk = zleft > sizeof(rbuf) ? sizeof(rbuf) : zleft;
        if (!read_exact(rfd, rbuf, chunk)) { close(rfd); return false; }
        for (size_t i = 0; i < chunk; i++) {
            if (rbuf[i] != 0) { close(rfd); return false; }
        }
        zleft -= chunk;
    }
    close(rfd);
    return true;
}

static bool save_gzip_backup(const char *gz_path, const uint8_t *data, size_t len) {
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", gz_path);
    int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out_fd < 0) return false;

    int pfd[2];
    if (pipe(pfd) != 0) { close(out_fd); return false; }
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); close(out_fd); return false; }
    if (pid == 0) {
        close(pfd[1]);
        dup2(pfd[0], 0);
        dup2(out_fd, 1);
        close(pfd[0]);
        close(out_fd);
        execlp("gzip", "gzip", "-1", "-c", (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);
    bool ok = write_exact(pfd[1], data, len);
    close(pfd[1]);
    int st = 0;
    waitpid(pid, &st, 0);
    fsync(out_fd);
    close(out_fd);
    if (!ok || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        unlink(tmp_path);
        return false;
    }
    return rename(tmp_path, gz_path) == 0;
}

static uint8_t *load_gzip_backup(const char *gz_path, size_t *out_len) {
    int in_fd = open(gz_path, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) return NULL;
    int pfd[2];
    if (pipe(pfd) != 0) { close(in_fd); return NULL; }
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); close(in_fd); return NULL; }
    if (pid == 0) {
        close(pfd[0]);
        dup2(in_fd, 0);
        dup2(pfd[1], 1);
        close(in_fd);
        close(pfd[1]);
        execlp("gzip", "gzip", "-d", "-c", (char *)NULL);
        _exit(127);
    }
    close(in_fd);
    close(pfd[1]);
    uint8_t *buf = (uint8_t *)malloc(MAX_BOOT_PART_BYTES);
    if (!buf) { close(pfd[0]); waitpid(pid, NULL, 0); return NULL; }
    size_t total = 0;
    while (total < MAX_BOOT_PART_BYTES) {
        ssize_t n = read(pfd[0], buf + total, MAX_BOOT_PART_BYTES - total);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        total += (size_t)n;
    }
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || total < 8192) {
        free(buf);
        return NULL;
    }
    *out_len = total;
    return buf;
}

static inline int64_t decode_b_target(size_t pc_off, uint32_t insn) {
    if ((insn & 0xfc000000U) != 0x14000000U) return -1;
    int32_t simm26 = ((int32_t)(insn << 6)) >> 6;
    return (int64_t)pc_off + ((int64_t)simm26 * 4LL);
}

static bool find_pe_inittext_end(const uint8_t *kimg, size_t ksz, size_t primary_off, size_t *out_end) {
    uint32_t pe_off = get_le32(kimg + 0x3c);
    if (pe_off < 0x40U || pe_off + 24U + 0x70U > 0x1000U) return false;
    if (memcmp(kimg + pe_off, "PE\0\0", 4) != 0) return false;

    uint16_t machine = (uint16_t)kimg[pe_off + 4] | ((uint16_t)kimg[pe_off + 5] << 8);
    uint16_t nsec    = (uint16_t)kimg[pe_off + 6] | ((uint16_t)kimg[pe_off + 7] << 8);
    uint16_t opt_sz  = (uint16_t)kimg[pe_off + 20] | ((uint16_t)kimg[pe_off + 21] << 8);
    if (machine != 0xaa64U || nsec < 1U || opt_sz < 0x70U) return false;

    size_t sec_tbl = (size_t)pe_off + 24U + (size_t)opt_sz;
    if (sec_tbl + (size_t)nsec * 40U > 0x1000U) return false;

    uint32_t vsz0 = get_le32(kimg + sec_tbl + 8);
    uint32_t va0  = get_le32(kimg + sec_tbl + 12);
    size_t inittext_end = (size_t)va0 + (size_t)vsz0;
    if (inittext_end <= primary_off + 0x10000U || inittext_end > ksz) return false;
    if ((inittext_end & 0xfffU) != 0) return false;

    if (nsec >= 2U) {
        uint32_t va1 = get_le32(kimg + sec_tbl + 40U + 12U);
        if ((size_t)va1 != inittext_end) return false;
    }
    *out_end = inittext_end;
    return true;
}

static int patch_slot_a_buffer(uint8_t *img, size_t body_sz, size_t pgsz, size_t ksz, bool *already) {
    *already = false;
    uint8_t *kimg = img + pgsz;
    if (memcmp(kimg + 56, "ARM\x64", 4) != 0) return -2;

    uint32_t code1 = get_le32(kimg + 4);
    int64_t b_tgt = decode_b_target(4U, code1);
    if (b_tgt <= 0 || (size_t)b_tgt >= ksz) return -3;
    size_t target_off = (size_t)b_tgt;
    size_t stub_total = sizeof(STUB_BODY) + 4U;

    /* Check if Image+4 already jumps to an installed STUB_BODY */
    if (target_off + stub_total <= ksz &&
        memcmp(kimg + target_off, STUB_BODY, sizeof(STUB_BODY)) == 0) {
        uint32_t tail_b = get_le32(kimg + target_off + sizeof(STUB_BODY));
        int64_t orig_pe = decode_b_target(target_off + sizeof(STUB_BODY), tail_b);
        if (orig_pe <= 0 || (size_t)orig_pe >= ksz) return -3;

        /*
         * If an older patch placed STUB_BODY at primary_entry - 0x1000 on a kernel
         * like B27 where swapper_pg_dir sits directly below primary_entry (< 0x7000
         * zero bytes before target_off), self-heal by zeroing swapper_pg_dir back
         * to pristine state and relocating STUB_BODY into PE Section[0] inittext tail!
         */
        bool legacy_at_pre_pe = ((size_t)orig_pe == target_off + 0x1000U);
        bool legacy_safe = true;
        if (legacy_at_pre_pe) {
            if (target_off < 0x7000U) {
                legacy_safe = false;
            } else {
                for (size_t z = target_off - 0x7000U; z < target_off; z++) {
                    if (kimg[z] != 0) { legacy_safe = false; break; }
                }
            }
        }
        if (legacy_safe) {
            *already = true;
            return 0;
        }
        memset(kimg + target_off, 0, stub_total);
        target_off = (size_t)orig_pe;
    }

    if (target_off <= 0x11000U || target_off > ksz) return -4;

    /*
     * Place STUB_BODY in the SEGMENT_ALIGN padding at the end of PE Section[0]
     * (__inittext_end - 0x1000, directly after non-zero .altinstructions).
     * Unlike the gap before primary_entry (which holds 6 pages of zero-filled
     * static page tables idmap_pg_dir..swapper_pg_dir and has 0 padding on B27),
     * the tail of PE Section[0] contains zero NOLOAD/page-table symbols on B27,
     * B28, and B31 (~32-36 KiB pure alignment zeros) and is freed after init.
     */
    size_t inittext_end = 0;
    if (!find_pe_inittext_end(kimg, ksz, target_off, &inittext_end)) return -5;
    if (inittext_end < STUB_PAGE_BEFORE_INITEND + 0x400U) return -5;
    size_t stub_off = inittext_end - STUB_PAGE_BEFORE_INITEND;

    for (size_t zoff = stub_off - 0x400U; zoff < inittext_end; zoff++) {
        if (kimg[zoff] != 0) return -5;
    }
    for (size_t off = stub_off; off < stub_total + stub_off; off += 8) {
        uint8_t rel_pat[16];
        uint64_t va = 0xffffffc008000000ULL + (uint64_t)off;
        uint64_t rtype = 0x403ULL;
        for (int b = 0; b < 8; b++) rel_pat[b] = (uint8_t)(va >> (b * 8));
        for (int b = 0; b < 8; b++) rel_pat[8 + b] = (uint8_t)(rtype >> (b * 8));
        if (memmem(kimg, ksz, rel_pat, 16) != NULL) return -6;
    }

    int64_t fwd_words  = ((int64_t)stub_off - 4LL) / 4LL;
    int64_t back_words = ((int64_t)target_off - (int64_t)(stub_off + sizeof(STUB_BODY))) / 4LL;
    if (fwd_words < -(1LL << 25) || fwd_words >= (1LL << 25)) return -4;
    if (back_words < -(1LL << 25) || back_words >= (1LL << 25)) return -4;

    uint32_t branch_to_primary = 0x14000000U | ((uint32_t)back_words & 0x03ffffffU);
    uint32_t new_code1         = 0x14000000U | ((uint32_t)fwd_words & 0x03ffffffU);

    put_le32(kimg + 4, new_code1);
    memcpy(kimg + stub_off, STUB_BODY, sizeof(STUB_BODY));
    put_le32(kimg + stub_off + sizeof(STUB_BODY), branch_to_primary);

    uint8_t new_sig[256];
    if (!rsa_sign_avble(img, body_sz, new_sig)) return -7;
    memset(img + body_sz, 0, pgsz);
    memcpy(img + body_sz, new_sig, 256);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <patch-slot-a|flash-boot|restore-slot-a|test-patch> <arg1> <arg2>\n", argv[0]);
        return 1;
    }
    const char *cmd = argv[1];

    if (strcmp(cmd, "test-patch") == 0) {
        int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 2;
        uint8_t hdr[4096];
        if (!read_exact(fd, hdr, sizeof(hdr))) { close(fd); return 3; }
        size_t pgsz, ksz, body_sz, signed_sz;
        if (!parse_boot_sizes(hdr, &pgsz, &ksz, &body_sz, &signed_sz)) { close(fd); return 4; }
        uint8_t *img = (uint8_t *)malloc(signed_sz);
        if (!img) { close(fd); return 5; }
        if (!read_boot_image_fd(fd, img, body_sz, signed_sz)) { free(img); close(fd); return 6; }
        close(fd);
        if (!rsa_verify_avble(img, body_sz, img + body_sz)) { free(img); return 7; }
        bool already = false;
        int rc = patch_slot_a_buffer(img, body_sz, pgsz, ksz, &already);
        if (rc != 0) { free(img); return 10 - rc; }
        int ofd = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (ofd < 0 || !write_exact(ofd, img, signed_sz)) { free(img); if (ofd >= 0) close(ofd); return 8; }
        close(ofd);
        uint8_t sha[32]; char shex[65];
        sha256_mem(img, signed_sz, sha);
        hex_encode32(sha, shex);
        printf("{\"ok\":true,\"already\":%s,\"sha256\":\"%s\"}\n", already ? "true" : "false", shex);
        free(img);
        return 0;
    }

    if (strcmp(cmd, "patch-slot-a") == 0) {
        const char *part_dev = argv[2];
        const char *bak_gz = argv[3];
        int fd = open(part_dev, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { printf("{\"ok\":false,\"error\":\"open %s failed\"}\n", part_dev); return 1; }
        uint8_t hdr[4096];
        if (!read_exact(fd, hdr, sizeof(hdr))) { close(fd); printf("{\"ok\":false,\"error\":\"read header failed\"}\n"); return 1; }
        size_t pgsz, ksz, body_sz, signed_sz;
        if (!parse_boot_sizes(hdr, &pgsz, &ksz, &body_sz, &signed_sz)) {
            close(fd);
            printf("{\"ok\":false,\"error\":\"unsupported boot_a header\"}\n");
            return 1;
        }
        uint8_t *img = (uint8_t *)malloc(signed_sz);
        if (!img || !read_boot_image_fd(fd, img, body_sz, signed_sz)) {
            free(img); close(fd);
            printf("{\"ok\":false,\"error\":\"read boot_a image failed\"}\n");
            return 1;
        }
        close(fd);
        if (!rsa_verify_avble(img, body_sz, img + body_sz)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"boot_a AVB_LE signature mismatch; skipped\"}\n");
            return 1;
        }
        bool already = false;
        uint8_t *orig_copy = (uint8_t *)malloc(signed_sz);
        if (!orig_copy) { free(img); return 1; }
        memcpy(orig_copy, img, signed_sz);

        int rc = patch_slot_a_buffer(img, body_sz, pgsz, ksz, &already);
        if (rc != 0) {
            free(orig_copy); free(img);
            printf("{\"ok\":false,\"skipped\":true,\"rc\":%d}\n", rc);
            return 2;
        }
        if (already) {
            uint8_t sha[32]; char shex[65];
            sha256_mem(img, signed_sz, sha);
            hex_encode32(sha, shex);
            free(orig_copy); free(img);
            printf("{\"ok\":true,\"status\":\"already_patched\",\"sha256\":\"%s\"}\n", shex);
            return 0;
        }
        if (access(bak_gz, R_OK) != 0) {
            if (!save_gzip_backup(bak_gz, orig_copy, signed_sz)) {
                free(orig_copy); free(img);
                printf("{\"ok\":false,\"error\":\"failed to save boot_a backup\"}\n");
                return 1;
            }
        }
        free(orig_copy);

        char shex[65];
        if (!write_and_verify_partition(part_dev, img, signed_sz, shex)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"write/verify boot_a failed\"}\n");
            return 1;
        }
        free(img);
        printf("{\"ok\":true,\"status\":\"patched\",\"sha256\":\"%s\"}\n", shex);
        return 0;
    }

    if (strcmp(cmd, "flash-boot") == 0) {
        const char *img_path = argv[2];
        const char *part_dev = argv[3];
        int fd = open(img_path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { printf("{\"ok\":false,\"error\":\"open boot image failed\"}\n"); return 1; }
        uint8_t hdr[4096];
        if (!read_exact(fd, hdr, sizeof(hdr))) { close(fd); return 1; }
        size_t pgsz, ksz, body_sz, signed_sz;
        if (!parse_boot_sizes(hdr, &pgsz, &ksz, &body_sz, &signed_sz)) {
            close(fd);
            printf("{\"ok\":false,\"error\":\"invalid boot image header\"}\n");
            return 1;
        }
        uint8_t *img = (uint8_t *)malloc(signed_sz);
        if (!img || !read_boot_image_fd(fd, img, body_sz, signed_sz)) {
            free(img); close(fd);
            printf("{\"ok\":false,\"error\":\"read boot image failed\"}\n");
            return 1;
        }
        close(fd);
        if (!rsa_verify_avble(img, body_sz, img + body_sz)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"AVB_LE RSA-2048 signature verification failed\"}\n");
            return 1;
        }
        char shex[65];
        if (!write_and_verify_partition(part_dev, img, signed_sz, shex)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"flash/readback verification failed\"}\n");
            return 1;
        }
        free(img);
        printf("{\"ok\":true,\"bytes\":%zu,\"sha256\":\"%s\"}\n", signed_sz, shex);
        return 0;
    }

    if (strcmp(cmd, "restore-slot-a") == 0) {
        const char *bak_gz = argv[2];
        const char *part_dev = argv[3];
        size_t raw_len = 0;
        uint8_t *img = load_gzip_backup(bak_gz, &raw_len);
        if (!img) { printf("{\"ok\":false,\"error\":\"failed to decompress backup\"}\n"); return 1; }
        size_t pgsz, ksz, body_sz, signed_sz;
        if (raw_len < 4096 || !parse_boot_sizes(img, &pgsz, &ksz, &body_sz, &signed_sz) || raw_len < signed_sz) {
            free(img);
            printf("{\"ok\":false,\"error\":\"invalid backup header\"}\n");
            return 1;
        }
        if (!rsa_verify_avble(img, body_sz, img + body_sz)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"backup AVB_LE signature check failed\"}\n");
            return 1;
        }
        char shex[65];
        if (!write_and_verify_partition(part_dev, img, signed_sz, shex)) {
            free(img);
            printf("{\"ok\":false,\"error\":\"restore/readback failed\"}\n");
            return 1;
        }
        free(img);
        printf("{\"ok\":true,\"restored\":true,\"sha256\":\"%s\"}\n", shex);
        return 0;
    }

    return 1;
}
