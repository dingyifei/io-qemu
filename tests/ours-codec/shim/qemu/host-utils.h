/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_HOST_UTILS_H
#define SHIM_HOST_UTILS_H
static inline uint64_t muldiv64(uint64_t a, uint32_t b, uint32_t c) { return (uint64_t)((unsigned __int128)a * b / c); }
static inline int ctz32(uint32_t v) { return v ? __builtin_ctz(v) : 32; }
static inline int ctpop32(uint32_t v) { return __builtin_popcount(v); }
#endif
