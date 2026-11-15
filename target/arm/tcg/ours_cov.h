/*
 * Patch D (EMU-ONLY, off by default): non-perturbing executed-range logger.
 * Environment: OURS_COV=<ranges/watch file>  OURS_COV_OUT=<output file>.
 * See ours_cov.c for the design and the file formats.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OURS_COV_H
#define OURS_COV_H

#include "exec/ours-cov.h"   /* ours_cov_on, ours_cov_suppress (patch D2) */

/* translation time: cheap prefilter, true if some range or watch address may match this instruction address */
bool ours_cov_candidate(uint32_t pc);
/* translation time: record for the ranges (of any core) that contain pc and that neither this TB nor an earlier run saw; NULL if none */
void *ours_cov_new_hit_rec(void **tb_list, uint32_t pc, uint32_t insn_idx);
/* translation time: record for the watch entry/entries at pc, one per call (idx counts from 0); NULL when idx is past the last */
void *ours_cov_new_watch_rec(void **tb_list, uint32_t pc, uint32_t insn_idx, int idx);
/* translation time, at tb_stop: tell the records of this TB how many instructions the TB has */
void ours_cov_tb_end(void *tb_list, uint32_t tb_insns);

#endif
