/* MAX77713 stand-in register file: the pointer and storage logic, with no QEMU include so that a host-side test can include it (EMU-ONLY harness).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION H74: a plain 256-byte register file. Every register resets to 0 (UNK: no value is taken from a sheet), every written byte
 * is stored and read back, the register pointer auto-increments (wraps at 0xff) and persists across a STOP, there is no identity register, no read-only register, no
 * write-1-to-clear bit and no behaviour. Message layout: a write is START, register byte, data byte, STOP;
 * a read is START, register byte, STOP, START, one read byte, STOP. The same code serves the combined (RESTART) form because the pointer survives a restart. */
#ifndef OURS_PMIC77713_CORE_H
#define OURS_PMIC77713_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct Pmic77713Core {
    uint8_t regs[256];
    uint8_t pointer;
    bool selected;                    /* the register pointer byte of this write transfer has been received */
} Pmic77713Core;

static inline void pmic77713_core_reset(Pmic77713Core *c)
{
    memset(c, 0, sizeof(*c));         /* UNK reset value 0 for every register; no identity register */
}

/* START in the write direction: the next byte is the register pointer. */
static inline void pmic77713_core_start_send(Pmic77713Core *c)
{
    c->selected = false;
}

/* One byte written by the controller. Returns -1 when the byte was the register pointer, else the register number that was stored (every register is writable). */
static inline int pmic77713_core_send(Pmic77713Core *c, uint8_t data)
{
    int reg;

    if (!c->selected) {
        c->pointer = data;
        c->selected = true;
        return -1;
    }
    reg = c->pointer;
    c->regs[c->pointer++] = data;
    return reg;
}

/* One byte read by the controller from the pointer; the pointer advances. *reg_out receives the register number. */
static inline uint8_t pmic77713_core_recv(Pmic77713Core *c, uint8_t *reg_out)
{
    uint8_t reg = c->pointer++;

    *reg_out = reg;
    return c->regs[reg];
}

#endif
