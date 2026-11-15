/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours-nand-ctrl: a register-backed SPI-NAND controller with one attached
 * GigaDevice-style SPI-NAND die, for the application core of the BES
 * best1700 machine.  Written from our own decode of the guest firmware's
 * use of the block.
 */
#ifndef OURS_NAND_H
#define OURS_NAND_H

#include "exec/memory.h"

#define TYPE_OURS_NAND_CTRL "ours-nand-ctrl"

/*
 * Create, realize and map the controller.
 *
 *   space      the AP core's address space (core[0].space on the host machine)
 *   ctrl_base  base of the 0x1000-byte register block (0x40198000)
 *   cache_base base of the 0x10000-byte page-cache aperture (0x34000000)
 *
 * Both regions are added as overlapping subregions with priority 3, so they
 * win over a catch-all peripheral region underneath.  The device has no IRQ
 * and no DMA master of its own.
 */
void ours_nand_create(MemoryRegion *space, hwaddr ctrl_base, hwaddr cache_base);

/*
 * Hooks for a host DMA model.  Not used until
 * the host DMA patch is applied.
 *
 *   ours_nand_rx_pending()   number of bytes waiting in the RX FIFO
 *   ours_nand_set_rx_kick()  register a callback the device calls right after
 *                            a command has loaded RX bytes while the RX DMA
 *                            enable bit (+0x1c bit 2) is set
 */
typedef void (*OursNandKickFn)(void *opaque);

uint32_t ours_nand_rx_pending(void);
void ours_nand_set_rx_kick(OursNandKickFn fn, void *opaque);

#endif /* OURS_NAND_H */
