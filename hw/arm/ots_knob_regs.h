/* Pure register rules of the OTS knob model (no QEMU includes, so a host test can include it as is).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION H57: OTS reg 0x06 reset/ready flags, minimal model; no public chip sheet.
 *
 * What is modelled: register 0x06 (the first configuration register). A write with
 * bit 7 set is a reset request; a read-back after 10 ms is expected to find bits 7 and 3 reading 0.
 * Rule: bit 7 of a write is a self-clearing reset request. It is never stored; it reads back as 1 while the virtual clock is inside
 * OTS_RESET_NS after the write, and as 0 afterwards. The window is a pure function of (state, now): no timer, no state change on a
 * read (computed at read time from the virtual clock, with no timer).
 * Every other bit of register 0x06 stays plain echo storage as before (assumption A3).
 * The reset window satisfies that read-back test (bits 7 and 3 against the mask 0x88): the test needs
 * bits 7 and 3 to read 0, so the read must return 0 in bit 7 once the window has closed.
 *
 * NOT established (no public evidence; the model stays minimal and says so): how long the real reset takes (OTS_RESET_NS is a harness
 * choice below the 10 ms read-back delay), what bit 3 means (it is echoed and never set), whether the reset restores register defaults, clears pending motion or the
 * IRQ line (nothing is restored or cleared here), and the register's power-up value (0x00 here).
 * The PixArt PAT9125EL datasheet lists register 0x06 as "Software power down and reset", reset value 0x17, with no bit decode (PDF
 * page 12, register list; supporting analogy only, a different chip: it reads ID 0x31/0x91 where this chip reads 0x58/0x5b).
 *
 * There is no image-specific branch: the rule looks at the register number and bit 7 of the written byte only. */
#ifndef OTS_KNOB_REGS_H
#define OTS_KNOB_REGS_H

#include <stdint.h>

#define OTS_REG_CONFIG1   0x06
#define OTS_CFG1_RESET    0x80          /* bit 7: reset request, self-clearing */
#define OTS_RESET_NS      1000000LL     /* 1 ms virtual: HARNESS choice; any value above 0 and below the 10 ms read-back delay gives the same result */

/* Write of register 0x06 at virtual time now_ns. Returns the byte to store in the register file; updates *rst_until_ns when bit 7 is set.
 * A write without bit 7 leaves a running window alone (no evidence either way). */
static inline uint8_t ots_cfg1_write(uint8_t data, int64_t now_ns, int64_t *rst_until_ns)
{
    if (data & OTS_CFG1_RESET) {
        *rst_until_ns = now_ns + OTS_RESET_NS;
    }
    return data & (uint8_t)~OTS_CFG1_RESET;
}

/* Read of register 0x06 at virtual time now_ns: the stored byte, with bit 7 set while the reset window is open.
 * Pure: the same (stored, now_ns, rst_until_ns) always gives the same byte. A clock that reads earlier than the write counts as
 * inside the window. rst_until_ns = 0 means no reset was ever requested (the virtual clock is never negative). */
static inline uint8_t ots_cfg1_read(uint8_t stored, int64_t now_ns, int64_t rst_until_ns)
{
    return now_ns < rst_until_ns ? (stored | OTS_CFG1_RESET) : stored;
}

#endif
