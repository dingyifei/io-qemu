/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-le-ccm: our own AES-128 + LE Link Layer AES-CCM (M=4, L=2), for harness use.
 * Written from the public AES (FIPS-197) and CCM definitions and checked against FIPS-197 C.1 and the
 * Core spec sample data by a known-answer test (tests/ours/kat_test.c, run by tests/ours/run-air-test.sh). ours_aes128_encrypt is used by the AES group model in
 * best1700_btc_baseband.c; the CCM and pairing functions by our virtual central (ours_btc_air.c). HARNESS use only. */
#ifndef OURS_LE_CCM_H
#define OURS_LE_CCM_H
#include <stdint.h>
#include <stddef.h>

void ours_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);

/* sk, iv: LSO-first as in the sample data (iv = IV_C(4) then IV_P(4), LL byte order).
 * direction: 1 = central->peripheral, 0 = peripheral->central. header: PDU header byte (only LLID is
 * authenticated: NESN/SN/MD masked). Encrypts len bytes of in into out (len+4 bytes: payload then MIC). */
void ours_le_ccm_encrypt(const uint8_t sk[16], const uint8_t iv[8], uint64_t counter, int direction,
                         uint8_t header, const uint8_t *in, size_t len, uint8_t *out);
/* Decrypts len payload bytes + 4 MIC bytes (in has len+4). Returns 1 if the MIC is valid, else 0. */
int ours_le_ccm_decrypt(const uint8_t sk[16], const uint8_t iv[8], uint64_t counter, int direction,
                        uint8_t header, const uint8_t *in, size_t len, uint8_t *out);

/* SMP legacy pairing functions (Core spec Vol 3 Part H 2.2.3 / 2.2.4). ALL arguments are MSO first, as the spec prints
 * numbers (so a field taken from an air PDU, which is LSO first, must be reversed by the caller). preq/pres: the 7-byte
 * Pairing Request/Response PDUs; ia/ra: 6-byte addresses; iat/rat: 0 public, 1 random. */
void ours_smp_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
                 int iat, int rat, const uint8_t ia[6], const uint8_t ra[6], uint8_t out[16]);
void ours_smp_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16]);
#endif
