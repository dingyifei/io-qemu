/*
 * Patch D2 (OURS_COV, EMU-ONLY, off by default): hooks that the generic
 * translation code (accel/tcg/translator.c, translate-all.c) uses to keep the
 * coverage logger of patch D from changing where a TB is cut.  Everything here
 * is a no-op unless OURS_COV and OURS_COV_OUT are set.  See
 * target/arm/tcg/ours_cov.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef EXEC_OURS_COV_H
#define EXEC_OURS_COV_H

/* true when OURS_COV and OURS_COV_OUT are set and the file parsed; set once before any vCPU exists, never changes */
extern bool ours_cov_on;
/* per translating thread: true while tb_gen_code retries a TB WITHOUT the logger (translate.c emits no helper) */
extern __thread bool ours_cov_suppress;

/* test diagnostic OURS_COV_TEST_NOFIX (tcg/tcg.c, declared in tcg/tcg.h too): bit 0 no op-limit correction, bit 1 no logger-free retry,
 * bit 2 (patch D3) the had-helpers flag is set only at the end of the translation as in D2 */
extern int ours_cov_nofix;
/* patch D3 (tcg/tcg.c): where the last -2 of this thread came from: 0 other, 1 temps, 2 frame, 3 code size; reset at each attempt */
extern __thread int ours_tb_overflow_cause;

/* tb_gen_code entry: a new TB starts, logger enabled again */
void ours_cov_tb_begin(void);
/* tb_gen_code, at restart_translate: a new translation attempt of the same TB starts; nothing has been emitted in it yet (patch D3) */
void ours_cov_attempt_begin(void);
/*
 * translate.c, BEFORE the first TCG op of a logger helper is emitted (patch D3): the running attempt now carries logger
 * code, so a -2 that any later step raises (temp or frame exhaustion during the translation, code size or relocation in
 * tcg_gen_code) is one the logger may have caused.  Must precede the emission: tcg_constant_ptr() itself allocates a temp.
 * Patch D4: rec is the record (already linked into the attempt's list) whose helper is about to be emitted; the retry drops
 * the hooks of all records noted in the failed attempt and counts them as misses (M lines, ours_cov.c).
 */
void ours_cov_note_helper_emitted(void *rec);
/*
 * tb_gen_code, host code of the attempt passed the 16-bit limit (-2): true when this attempt carried logger helpers and
 * the logger-free attempt with the same instruction limit (attempt_max) must be tried first; the logger is then off for
 * the rest of this TB.  icount = instructions that the failed attempt had translated when the -2 was raised (the
 * translator updates *max_insns after every instruction, so this is the count so far for a -2 raised during the translation).
 */
bool ours_cov_tb_overflow(uint64_t pc, int attempt_max, int icount);
/* translator_loop: the raw op count reached the limit, the count without the logger's ops did not (and no insn limit hit) */
void ours_cov_note_ops_avoided(uint64_t pc, int num_insns);
/* tb_gen_code: the code buffer is full and a flush (and an exit of the vCPU loop) follows */
void ours_cov_note_flush(uint64_t pc);

#endif
