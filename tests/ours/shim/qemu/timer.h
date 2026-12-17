/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's qemu/timer.h (test only): a virtual clock that the test advances by hand. */
#ifndef SHIM_TIMER_H
#define SHIM_TIMER_H
#include <stdint.h>
#define QEMU_CLOCK_VIRTUAL 1
extern int64_t shim_clock_ns;
static inline int64_t qemu_clock_get_ns(int type) { (void)type; return shim_clock_ns; }
static inline int64_t qemu_clock_get_ms(int type) { (void)type; return shim_clock_ns / 1000000; }
/* the OTA sender's snapshot timer (the test never fires it by itself) */
typedef struct QEMUTimer { void (*cb)(void *); void *opaque; int64_t expire_ms; } QEMUTimer;
static inline QEMUTimer *timer_new_ms(int type, void (*cb)(void *), void *opaque)
{
    static QEMUTimer t; (void)type; t.cb = cb; t.opaque = opaque; t.expire_ms = -1; return &t;
}
static inline void timer_mod(QEMUTimer *t, int64_t when) { t->expire_ms = when; }
#endif
