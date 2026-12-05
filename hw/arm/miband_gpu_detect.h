/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours: two opt-in GPU detectors for drawing faults that only real hardware would show (harness assumptions H92 and
 * H93, docs/scenarios.md). Default off: with OURS_GPUDET_JUNK and OURS_GPUDET_STALE unset nothing is resolved, no hook is
 * installed and miband_gpu_det_active stays false, so every call site below is a not-taken branch.
 *
 *  junk  (OURS_GPUDET_JUNK=ADDR:LEN): after each GPU submission the window is filled with an address-keyed noise byte
 *        (never 0x00/0xff); a texel the GPU samples in the window that still equals the noise is a byte the guest did
 *        not write since the last submission. A run of OURS_GPUDET_JUNK_RUN (default 8) consecutive such texel reads
 *        (an immediate re-read of the same byte is not counted again, so any sampling mode builds runs) gives one
 *        "junk" flag. A run can revisit bytes, so under linear or scaled sampling it may cover fewer distinct bytes.
 *        Guest-visible: the window's bytes change.
 *  stale (OURS_GPUDET_STALE=ADDR:LEN, ADDR = the alias treated as write-back cacheable): a shadow of what DRAM holds
 *        under a write-back cache that never evicts. A line clean (DCCMVAC, DCCMVAU, DCCIMVAC) by the chosen core copies
 *        RAM->shadow, a set/way clean copies the whole window, GPU pixel writes go to the shadow too. Flags: "stale" (a sampled source byte
 *        differs from the shadow), "stale-target" (a blended destination byte differs), "inval-drop" (DCIMVAC/DCISW on a
 *        line whose RAM differs from the shadow: a CPU or DMA write the invalidate discards). After a flag the line is
 *        resynced (one fault, one flag); repeats per line are counted for the exit summary. Not guest-visible.
 *  Both: refused unless TCG is single-threaded (-icount or -accel tcg,thread=single), refused with
 *        MIBAND_GPU_VERIFY=1, and refused when the two windows are the same memory (also through two aliases).
 */
#ifndef MIBAND_GPU_DETECT_H
#define MIBAND_GPU_DETECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern bool miband_gpu_det_active;

/* best1700 init: read the switches; resolver = the GPU's bus resolver (guest address -> host pointer). */
void miband_gpu_det_setup(uint8_t *(*resolve)(void *, uint32_t, size_t, bool), void *opaque);
/* gpu_source_sample: the texel's first byte and its byte count; x, y are source coordinates. */
void miband_gpu_det_source(const uint8_t *p, unsigned bytes, int x, int y);
/* blend destination read (before) and every GPU pixel write (after). */
void miband_gpu_det_target_read(const uint8_t *p, unsigned bytes);
void miband_gpu_det_target_written(const uint8_t *p, unsigned bytes);
/* after each submitted command buffer has been processed. */
void miband_gpu_det_submit_end(uint32_t cmd_address);
/* true around model-internal source reads that are not GPU reads (the diagnostic pre-sample). */
void miband_gpu_det_pause(bool on);

#endif
