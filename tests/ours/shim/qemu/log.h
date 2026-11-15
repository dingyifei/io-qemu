/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for QEMU's qemu/log.h (test only): the format arguments are type-checked and the calls counted. */
#ifndef SHIM_LOG_H
#define SHIM_LOG_H
#define LOG_UNIMP 1
#define LOG_GUEST_ERROR 2
extern unsigned shim_log_calls;
#define qemu_log_mask(m, ...) do { (void)(m); (void)sizeof(printf(__VA_ARGS__)); shim_log_calls++; } while (0)
#endif
