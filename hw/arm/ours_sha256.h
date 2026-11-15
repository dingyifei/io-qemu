/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-sha256: our own SHA-256 (FIPS 180-4), for the virtual central's app-protocol proof only. HARNESS use. */
#ifndef OURS_SHA256_H
#define OURS_SHA256_H
#include <stdint.h>
#include <stddef.h>
void ours_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
#endif
