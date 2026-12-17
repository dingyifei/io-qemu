/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_LOG_H
#define SHIM_LOG_H
#define LOG_UNIMP 1
#define LOG_GUEST_ERROR 2
#define CPU_LOG_INT 4
extern unsigned shim_unimp;
#define qemu_log_mask(m, ...) do { if ((m) == LOG_UNIMP) { shim_unimp++; } (void)sizeof(printf(__VA_ARGS__)); } while (0)
#endif
