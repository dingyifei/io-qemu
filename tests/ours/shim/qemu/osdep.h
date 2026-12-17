/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's osdep.h, only for the host test of hw/arm/ours_btc_air.c (tests/ours/air_test.c). */
#ifndef SHIM_OSDEP_H
#define SHIM_OSDEP_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stddef.h>
#define G_N_ELEMENTS(x) (sizeof(x) / sizeof((x)[0]))
/* what the OTA sender glue uses */
#include <sys/stat.h>
#include <sys/types.h>
static inline void *g_malloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) { abort(); } return p; }
static inline void g_free(void *p) { free(p); }
static inline char *g_strdup(const char *s) { char *d = strdup(s); if (!d) { abort(); } return d; }
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#endif
