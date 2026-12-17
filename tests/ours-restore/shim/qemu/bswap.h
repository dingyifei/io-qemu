/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_BSWAP_H
#define SHIM_BSWAP_H
static inline uint16_t lduw_le_p(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | (b[1] << 8)); }
static inline uint32_t ldl_le_p(const void *p) { const uint8_t *b = p; return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24); }
static inline uint32_t ldl_be_p(const void *p) { const uint8_t *b = p; return b[3] | (b[2] << 8) | (b[1] << 16) | ((uint32_t)b[0] << 24); }
static inline void stw_le_p(void *p, uint16_t v) { uint8_t *b = p; b[0] = v & 0xff; b[1] = v >> 8; }
static inline void stl_le_p(void *p, uint32_t v) { uint8_t *b = p; b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }
static inline void stl_be_p(void *p, uint32_t v) { uint8_t *b = p; b[3] = v; b[2] = v >> 8; b[1] = v >> 16; b[0] = v >> 24; }
#endif
