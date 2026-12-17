/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_IRQ_H
#define SHIM_IRQ_H
typedef int *qemu_irq;
static inline void qemu_set_irq(qemu_irq i, int v) { if (i) { *i = v; } }
#endif
