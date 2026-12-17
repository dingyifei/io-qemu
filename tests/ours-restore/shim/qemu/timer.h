/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's qemu/timer.h (test only): a virtual clock moved by shim_run_to(), which fires the timers in time order. */
#ifndef SHIM_TIMER_H
#define SHIM_TIMER_H
#define QEMU_CLOCK_VIRTUAL 1
#define NANOSECONDS_PER_SECOND 1000000000LL
typedef struct QEMUTimer { void (*cb)(void *); void *opaque; int64_t at; bool on; } QEMUTimer;
extern int64_t shim_clock_ns;
extern QEMUTimer shim_timers[64];
extern unsigned shim_timer_n;
static inline int64_t qemu_clock_get_ns(int type) { (void)type; return shim_clock_ns; }
static inline int64_t qemu_clock_get_ms(int type) { (void)type; return shim_clock_ns / 1000000; }
static inline QEMUTimer *timer_new_ns(int type, void (*cb)(void *), void *opaque)
{
    (void)type; assert(shim_timer_n < 64);
    QEMUTimer *t = &shim_timers[shim_timer_n++]; t->cb = cb; t->opaque = opaque; t->on = false; return t;
}
static inline void timer_mod(QEMUTimer *t, int64_t at) { t->at = at; t->on = true; }
static inline void timer_mod_ns(QEMUTimer *t, int64_t at) { timer_mod(t, at); }
static inline void timer_del(QEMUTimer *t) { t->on = false; }
static inline void timer_free(QEMUTimer *t) { t->on = false; }
static inline bool timer_pending(const QEMUTimer *t) { return t->on; }
static inline int64_t timer_expire_time_ns(const QEMUTimer *t) { return t->on ? t->at : -1; }
#endif
