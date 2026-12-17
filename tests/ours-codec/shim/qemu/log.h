/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_LOG_H
#define SHIM_LOG_H
#define LOG_UNIMP 1
#define LOG_GUEST_ERROR 2
#define CPU_LOG_EXEC 4
extern unsigned shim_bad;   /* logged guest errors and unsupported accesses */
extern int qemu_loglevel;
#define qemu_log_mask(m, ...) do { shim_bad++; printf(__VA_ARGS__); } while (0)
static inline void qemu_set_log(int l, void *e) { (void)l; (void)e; }
static inline void qemu_set_dfilter_ranges(const char *r, void *e) { (void)r; (void)e; }
#endif
