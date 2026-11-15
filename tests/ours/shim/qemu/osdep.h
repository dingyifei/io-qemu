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
#endif
