/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Live (keyboard-driven) input hooks used by the LCDC display window (OURS_LCDC_WINDOW=1).
 * HARNESS ASSUMPTION: every timing and step value behind these hooks is a harness choice. */
#ifndef OURS_LIVE_H
#define OURS_LIVE_H
#include <stdbool.h>
void ours_knob_live_step(int dir);   /* dir -1/+1: one gesture of two samples of dir * OURS_KNOB_STEP counts, 50 ms virtual apart */
void ours_crown_live(bool down);     /* crown key edge with press stretch / auto-release / 5th-press guard */
/* Input socket (hw/arm/ours_input_sock.c, P-QB-02, HARNESS ASSUMPTION H73): the SAME device-side actions as the scripted inputs, applied by the
 * round hook of the vCPU loop (or, as the tick carrier, by a virtual-clock tick). ours_knob_inject = the body of the OURS_KNOB_SCRIPT timer (queue
 * one sample, IRQ falls); ours_crown_inject = the body of the OURS_CROWN_SCRIPT timer (one press/release edge). No stretch, no auto-release, no
 * press guard: like a script. */
bool ours_knob_present(void);
bool ours_knob_inject(int x, int y);   /* true = queued (or no knob device: nothing was refused), false = the sensor's sample queue was full and the sample was dropped */
bool ours_crown_present(void);
void ours_crown_inject(bool down);
/* Called by icount_handle_deadline() (accel/tcg/tcg-accel-ops-icount.c) at the start of every round of the round-robin vCPU loop, BQL held, after the
 * virtual-clock timers that are due have run. NULL unless the input socket module armed the hook carrier. */
extern void (*ours_input_round_hook)(void);
/* The S4 snapshot key pair input.tick (hw/arm/s4_snapshot.c): the tick in ms as text when the tick carrier is armed, else NULL (no key pair). */
const char *ours_input_tick_key(void);
/* Scenario events (hw/arm/ours_input_sock.c, WS2): called by the devices, each returns at once unless OURS_SCENARIO armed the engine. */
#include <stdint.h>
void ours_scn_frame(unsigned idx);                                      /* the LCDC started frame idx (1-based) */
void ours_scn_register_gpio(const void *ctl, int block);                /* a GPIO controller names itself: block 0 = main, 1 = second */
void ours_scn_gpio_in(const void *ctl, unsigned pin, bool level);       /* the board drove an input line */
void ours_scn_gpio_out(const void *ctl, unsigned bank, uint32_t levels);/* the 32 output levels of one bank after a register write */
/* Set by the input socket module only when a scenario has a bus trigger; called by accel/tcg/cputlb.c for every device load or store piece (BQL held):
 * core = CPU index, addr = physical address, size 1/2/4/8, val = the value as a little-endian guest sees it. NULL = no cost beyond the test. */
extern void (*ours_scn_bus_hook)(int core, uint64_t addr, unsigned size, bool write, uint64_t val);
/* Chip-reset injection (hw/arm/best1700.c, H90): OR bits into the application core's boot-mode word (zero = false; bits 0 changes nothing)
 * or mark the reset to clear it on every core (zero = true), then request a trapped reset; who names the source in the log.  Returns
 * OURS_CR_ACTION_OFF (nothing done) unless OURS_CHIP_RESET=1, OURS_CR_ACTION_DROPPED when a reset was already pending (the bits are
 * ORed in all the same, no new request), else OURS_CR_ACTION_REQUESTED. */
typedef enum { OURS_CR_ACTION_OFF, OURS_CR_ACTION_REQUESTED, OURS_CR_ACTION_DROPPED } OursCrAction;
OursCrAction ours_chip_reset_action(uint32_t bits, bool zero, const char *who);
#endif
