/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's osdep.h (test only: tests/ours-codec/codec_test.c). */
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
#define g_assert assert
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
typedef char gchar;
#define g_free free
#define g_strdup strdup
#define g_strdup_printf(f, n) strdup(n)
#endif
