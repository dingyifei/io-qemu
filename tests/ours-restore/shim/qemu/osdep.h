/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's osdep.h (test only: tests/ours-restore/restore_test.c). */
#ifndef SHIM_OSDEP_H
#define SHIM_OSDEP_H
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define G_N_ELEMENTS(x) (sizeof(x) / sizeof((x)[0]))
#define G_STATIC_ASSERT(x) _Static_assert(x, #x)
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
static inline int64_t g_get_monotonic_time(void) { return 0; }
#endif
