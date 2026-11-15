/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's qemu/bswap.h (test only): little-endian loads and stores by bytes. */
#ifndef SHIM_BSWAP_H
#define SHIM_BSWAP_H
#include <stdint.h>
static inline uint16_t lduw_le_p(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | (b[1] << 8)); }
static inline void stw_le_p(void *p, uint16_t v) { uint8_t *b = p; b[0] = v & 0xff; b[1] = v >> 8; }
static inline void stl_le_p(void *p, uint32_t v) { uint8_t *b = p; b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }
#endif
