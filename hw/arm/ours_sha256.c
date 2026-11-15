/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-sha256: own implementation written from FIPS 180-4; round constants are computed from the cube roots of the first
 * 64 primes and the initial values from the square roots of the first 8 primes (no table copied). */
#include <string.h>
#include <math.h>
#include "ours_sha256.h"

static uint32_t K[64], H0[8];
static int ready;
static uint32_t frac32(double x) { x -= floor(x); return (uint32_t)(x * 4294967296.0); }
static void init_tables(void)
{
    int n = 0;
    for (int p = 2; n < 64; p++) {
        int prime = 1;
        for (int d = 2; d * d <= p; d++) { if (p % d == 0) { prime = 0; break; } }
        if (!prime) { continue; }
        K[n] = frac32(cbrt((double)p));
        if (n < 8) { H0[n] = frac32(sqrt((double)p)); }
        n++;
    }
    ready = 1;
}
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, hh;
    for (int i = 0; i < 16; i++) { w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3]; }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25), ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22), mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
void ours_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint32_t h[8]; uint8_t tail[128]; size_t i, full = len / 64, rem = len % 64, tl;
    uint64_t bits = (uint64_t)len * 8;
    if (!ready) { init_tables(); }
    memcpy(h, H0, sizeof h);
    for (i = 0; i < full; i++) { block(h, data + 64 * i); }
    memset(tail, 0, sizeof tail); memcpy(tail, data + 64 * full, rem); tail[rem] = 0x80;
    tl = rem < 56 ? 64 : 128;
    for (i = 0; i < 8; i++) { tail[tl - 1 - i] = (uint8_t)(bits >> (8 * i)); }
    block(h, tail); if (tl == 128) { block(h, tail + 64); }
    for (i = 0; i < 8; i++) { out[4 * i] = h[i] >> 24; out[4 * i + 1] = h[i] >> 16; out[4 * i + 2] = h[i] >> 8; out[4 * i + 3] = h[i]; }
}
