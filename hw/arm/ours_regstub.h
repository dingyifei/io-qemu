/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-regstub: flat read-back register file (harness assumption), see ours_regstub.c */
#ifndef OURS_REGSTUB_H
#define OURS_REGSTUB_H

#include "exec/memory.h"

/* Map a size-byte read-back register file at base in space (overlap priority 3). */
void ours_regstub_create(MemoryRegion *space, hwaddr base, uint32_t size,
                         const char *label);

/* Map extra stubs from env var envname="base:size,..." (harness assumption). */
void ours_regstub_create_from_env(const char *envname, MemoryRegion *space);

/* Map the stubs listed as (base, size) pairs under a firmware profile key; returns how many (harness assumption). */
int ours_regstub_create_from_profile(const char *key, MemoryRegion *space);

/* Read-only erased flash (0xff) of the given size at base, overlap priority 3 (harness assumption). */
void ours_nor_tail_create(MemoryRegion *space, hwaddr base, uint64_t size);

/* Our own LCDC model; inert unless OURS_LCDC is set. */
#include "hw/irq.h"
#include "best1700_gpio.h"
bool ours_lcdc_create(MemoryRegion *space, AddressSpace *as, hwaddr base, qemu_irq irq,
                      Best1700GpioState *gpio);

#endif
