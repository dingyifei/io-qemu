/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's qemu/timer.h (test only): a virtual clock that the test advances by hand. */
#ifndef SHIM_TIMER_H
#define SHIM_TIMER_H
#include <stdint.h>
#define QEMU_CLOCK_VIRTUAL 1
extern int64_t shim_clock_ns;
static inline int64_t qemu_clock_get_ns(int type) { (void)type; return shim_clock_ns; }
static inline int64_t qemu_clock_get_ms(int type) { (void)type; return shim_clock_ns / 1000000; }
#endif
