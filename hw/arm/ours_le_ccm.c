/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-le-ccm: see ours_le_ccm.h. HARNESS ASSUMPTION: ours_aes128_encrypt is used by the AES group model in best1700_btc_baseband.c; the CCM and pairing functions are used by our virtual central (ours_btc_air.c). */
#include <string.h>
#include "ours_le_ccm.h"

static uint8_t sbox[256]; static int sbox_ready;
static uint8_t xtime(uint8_t a) { return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = xtime(a); b >>= 1; } return r; }
static void build_sbox(void)
{
    uint8_t inv[256] = {0};
    for (int a = 1; a < 256; a++) for (int b = 1; b < 256; b++) if (gmul(a, b) == 1) { inv[a] = b; break; }
    for (int a = 0; a < 256; a++) {
        uint8_t x = inv[a], y = x;
        for (int i = 0; i < 4; i++) { x = (uint8_t)((x << 1) | (x >> 7)); y ^= x; }
        sbox[a] = y ^ 0x63;
    }
    sbox_ready = 1;
}
static void expand_key(const uint8_t key[16], uint8_t rk[11][16])
{
    uint8_t w[44][4]; uint8_t rcon = 1;
    for (int i = 0; i < 4; i++) memcpy(w[i], key + 4 * i, 4);
    for (int i = 4; i < 44; i++) {
        uint8_t t[4]; memcpy(t, w[i - 1], 4);
        if (i % 4 == 0) {
            uint8_t u = t[0]; t[0] = sbox[t[1]]; t[1] = sbox[t[2]]; t[2] = sbox[t[3]]; t[3] = sbox[u];
            t[0] ^= rcon; rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++) w[i][j] = w[i - 4][j] ^ t[j];
    }
    for (int r = 0; r < 11; r++) for (int c = 0; c < 4; c++) memcpy(rk[r] + 4 * c, w[r * 4 + c], 4);
}
void ours_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    uint8_t rk[11][16], s[16], t[16];
    if (!sbox_ready) build_sbox();
    expand_key(key, rk);
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[0][i];
    for (int rnd = 1; rnd <= 10; rnd++) {
        for (int i = 0; i < 16; i++) t[i] = sbox[s[i]];
        for (int i = 0; i < 16; i++) s[i] = t[(i + 4 * (i % 4)) % 16];   /* ShiftRows, column-major */
        if (rnd != 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t *a = s + 4 * c, b[4];
                b[0] = xtime(a[0]) ^ (xtime(a[1]) ^ a[1]) ^ a[2] ^ a[3];
                b[1] = a[0] ^ xtime(a[1]) ^ (xtime(a[2]) ^ a[2]) ^ a[3];
                b[2] = a[0] ^ a[1] ^ xtime(a[2]) ^ (xtime(a[3]) ^ a[3]);
                b[3] = (xtime(a[0]) ^ a[0]) ^ a[1] ^ a[2] ^ xtime(a[3]);
                memcpy(a, b, 4);
            }
        }
        for (int i = 0; i < 16; i++) s[i] ^= rk[rnd][i];
    }
    memcpy(out, s, 16);
}

static void make_nonce(uint8_t nonce[13], const uint8_t iv[8], uint64_t counter, int direction)
{
    for (int i = 0; i < 5; i++) nonce[i] = (uint8_t)(counter >> (8 * i));
    nonce[4] = (nonce[4] & 0x7f) | (uint8_t)((direction & 1) << 7);
    memcpy(nonce + 5, iv, 8);
}
/* CBC-MAC over B0, B1(aad), payload blocks; returns the 4-byte tag */
static void cbc_mac(const uint8_t sk[16], const uint8_t nonce[13], uint8_t header,
                    const uint8_t *payload, size_t len, uint8_t mic[4])
{
    uint8_t x[16] = {0}, b[16];
    memset(b, 0, 16); b[0] = 0x49; memcpy(b + 1, nonce, 13); b[14] = (uint8_t)(len >> 8); b[15] = (uint8_t)len;
    for (int i = 0; i < 16; i++) x[i] ^= b[i];
    ours_aes128_encrypt(sk, x, x);
    memset(b, 0, 16); b[1] = 1; b[2] = header & 0xe3;
    for (int i = 0; i < 16; i++) x[i] ^= b[i];
    ours_aes128_encrypt(sk, x, x);
    for (size_t o = 0; o < len; o += 16) {
        size_t n = len - o < 16 ? len - o : 16;
        for (size_t i = 0; i < n; i++) x[i] ^= payload[o + i];
        ours_aes128_encrypt(sk, x, x);
    }
    memcpy(mic, x, 4);
}
static void ctr_block(const uint8_t sk[16], const uint8_t nonce[13], unsigned i, uint8_t out[16])
{
    uint8_t a[16]; a[0] = 0x01; memcpy(a + 1, nonce, 13); a[14] = (uint8_t)(i >> 8); a[15] = (uint8_t)i;
    ours_aes128_encrypt(sk, a, out);
}
void ours_le_ccm_encrypt(const uint8_t sk[16], const uint8_t iv[8], uint64_t counter, int direction,
                         uint8_t header, const uint8_t *in, size_t len, uint8_t *out)
{
    uint8_t nonce[13], mic[4], s[16];
    make_nonce(nonce, iv, counter, direction);
    cbc_mac(sk, nonce, header, in, len, mic);
    for (size_t o = 0; o < len; o += 16) {
        ctr_block(sk, nonce, 1 + (unsigned)(o / 16), s);
        for (size_t i = 0; i < 16 && o + i < len; i++) out[o + i] = in[o + i] ^ s[i];
    }
    ctr_block(sk, nonce, 0, s);
    for (int i = 0; i < 4; i++) out[len + i] = mic[i] ^ s[i];
}
int ours_le_ccm_decrypt(const uint8_t sk[16], const uint8_t iv[8], uint64_t counter, int direction,
                        uint8_t header, const uint8_t *in, size_t len, uint8_t *out)
{
    uint8_t nonce[13], mic[4], s[16], d = 0;
    make_nonce(nonce, iv, counter, direction);
    for (size_t o = 0; o < len; o += 16) {
        ctr_block(sk, nonce, 1 + (unsigned)(o / 16), s);
        for (size_t i = 0; i < 16 && o + i < len; i++) out[o + i] = in[o + i] ^ s[i];
    }
    cbc_mac(sk, nonce, header, out, len, mic);
    ctr_block(sk, nonce, 0, s);
    for (int i = 0; i < 4; i++) d |= (uint8_t)((in[len + i] ^ s[i]) ^ mic[i]);
    return d == 0;
}

void ours_smp_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
                 int iat, int rat, const uint8_t ia[6], const uint8_t ra[6], uint8_t out[16])
{
    uint8_t p1[16], p2[16], t[16];
    memcpy(p1, pres, 7); memcpy(p1 + 7, preq, 7); p1[14] = (uint8_t)rat; p1[15] = (uint8_t)iat;   /* pres||preq||rat'||iat' */
    memset(p2, 0, 4); memcpy(p2 + 4, ia, 6); memcpy(p2 + 10, ra, 6);                              /* padding||ia||ra */
    for (int i = 0; i < 16; i++) t[i] = r[i] ^ p1[i];
    ours_aes128_encrypt(k, t, t);
    for (int i = 0; i < 16; i++) t[i] ^= p2[i];
    ours_aes128_encrypt(k, t, out);
}
void ours_smp_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16])
{
    uint8_t rp[16];
    memcpy(rp, r1 + 8, 8); memcpy(rp + 8, r2 + 8, 8);   /* r1' || r2': least significant 64 bits of each */
    ours_aes128_encrypt(k, rp, out);
}
