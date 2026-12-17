/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in for hw/arm/s4_snapshot.h (test only): the snapshot calls do nothing. */
#ifndef SHIM_S4_SNAPSHOT_H
#define SHIM_S4_SNAPSHOT_H
#include <stddef.h>
typedef struct S4IO S4IO;
typedef void (*S4Fn)(S4IO *io, void *opaque);
static inline void s4_xfer(S4IO *io, void *p, size_t n) { (void)io; (void)p; (void)n; }
static inline void s4_register(const char *name, S4Fn fn, void *opaque) { (void)name; (void)fn; (void)opaque; }
#endif
