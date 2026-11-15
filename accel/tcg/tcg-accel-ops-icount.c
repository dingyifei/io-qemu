/*
 * QEMU TCG Single Threaded vCPUs implementation using instruction counting
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2014 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "sysemu/replay.h"
#include "sysemu/cpu-timers.h"
#include "qemu/main-loop.h"
#include "qemu/guest-random.h"
#include "exec/exec-all.h"

#include "tcg-accel-ops.h"
#include "tcg-accel-ops-icount.h"
#include "tcg-accel-ops-rr.h"

static int64_t icount_get_limit(void)
{
    int64_t deadline;

    if (replay_mode != REPLAY_MODE_PLAY) {
        /*
         * Include all the timers, because they may need an attention.
         * Too long CPU execution may create unnecessary delay in UI.
         */
        deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,
                                              QEMU_TIMER_ATTR_ALL);
        /* Check realtime timers, because they help with input processing */
        deadline = qemu_soonest_timeout(deadline,
                qemu_clock_deadline_ns_all(QEMU_CLOCK_REALTIME,
                                           QEMU_TIMER_ATTR_ALL));

        /*
         * Maintain prior (possibly buggy) behaviour where if no deadline
         * was set (as there is no QEMU_CLOCK_VIRTUAL timer) or it is more than
         * INT32_MAX nanoseconds ahead, we still use INT32_MAX
         * nanoseconds.
         */
        if ((deadline < 0) || (deadline > INT32_MAX)) {
            deadline = INT32_MAX;
        }

        return icount_round(deadline);
    } else {
        return replay_get_instructions();
    }
}

/*
 * S3-5 (EMU-ONLY speed study, ON by default; kill switch
 * OURS_S3_NO_ICOUNT_NOTIFY=0 (or empty), which restores the original notify of
 * every timer list; unset or any other value = on):
 *   in icount_notify_aio_contexts(), notify only the
 *   main-loop timer list of QEMU_CLOCK_VIRTUAL instead of every timer list of
 *   that clock.  The main-loop list's callback (qemu_timer_notify_cb) kicks the
 *   running vCPU out of its loop, which is part of the icount scheduling and is
 *   kept.  The other lists belong to AioContexts (the main loop's own
 *   AioContext among them); their callback (aio_timerlist_notify) only writes
 *   the AioContext's wake-up pipe so that the main thread polls again, which
 *   under icount computes nothing from the virtual clock
 *   (qemu_clock_use_for_deadline() is false) and costs a pipe write plus a BQL
 *   hand-over per call.  The virtual-clock timers of the MAIN-LOOP timer list are
 *   still run right below by this vCPU thread (qemu_clock_run_timers() runs that
 *   list only).  Timer lists of other AioContexts on QEMU_CLOCK_VIRTUAL are NOT
 *   run there: they run only when their AioContext is woken, and the notify that
 *   would wake it is the one skipped here.  None was found in the recipe
 *   configuration (a static search of the emulator sources), but an
 *   iothread, a block device or qtest could create one; this build prints an
 *   ours-warning line to stderr in those cases (system/vl.c).  =0 is the
 *   original behaviour; known risk: see the end of the file.
 */
static bool icount_skip_notify(void)
{
    static int skip = -1;

    if (skip < 0) {
        skip = ours_s3_switch_on("OURS_S3_NO_ICOUNT_NOTIFY");
    }
    return skip;
}

static void icount_notify_aio_contexts(void)
{
    /* Wake up other AioContexts.  */
    if (icount_skip_notify()) {
        ours_s3_notify_skipped++;
        qemu_clock_notify_main_loop_timerlist(QEMU_CLOCK_VIRTUAL);
    } else {
        qemu_clock_notify(QEMU_CLOCK_VIRTUAL);
    }
    qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
}

/* (EMU-ONLY, H73, default NULL = no effect): set by hw/arm/ours_input_sock.c when the input socket's hook carrier is armed. Called once per
 * round of the round-robin loop with the BQL held; it arms no timer, so it adds no virtual-clock deadline. */
void (*ours_input_round_hook)(void);

void icount_handle_deadline(void)
{
    assert(qemu_in_vcpu_thread());
    int64_t deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,
                                                  QEMU_TIMER_ATTR_ALL);

    /*
     * Instructions, interrupts, and exceptions are processed in cpu-exec.
     * Don't interrupt cpu thread, when these events are waiting
     * (i.e., there is no checkpoint)
     */
    if (deadline == 0) {
        icount_notify_aio_contexts();
    }
    if (ours_input_round_hook) {
        ours_input_round_hook();
    }
}

/* Distribute the budget evenly across all CPUs */
int64_t icount_percpu_budget(int cpu_count)
{
    int64_t limit = icount_get_limit();
    int64_t timeslice = limit / cpu_count;

    if (timeslice == 0) {
        timeslice = limit;
    }

    return timeslice;
}

void icount_prepare_for_run(CPUState *cpu, int64_t cpu_budget)
{
    int insns_left;

    /*
     * These should always be cleared by icount_process_data after
     * each vCPU execution. However u16.high can be raised
     * asynchronously by cpu_exit/cpu_interrupt/tcg_handle_interrupt
     */
    g_assert(cpu->neg.icount_decr.u16.low == 0);
    g_assert(cpu->icount_extra == 0);

    replay_mutex_lock();

    cpu->icount_budget = MIN(icount_get_limit(), cpu_budget);
    insns_left = MIN(0xffff, cpu->icount_budget);
    cpu->neg.icount_decr.u16.low = insns_left;
    cpu->icount_extra = cpu->icount_budget - insns_left;

    if (cpu->icount_budget == 0) {
        /*
         * We're called without the iothread lock, so must take it while
         * we're calling timer handlers.
         */
        qemu_mutex_lock_iothread();
        icount_notify_aio_contexts();
        qemu_mutex_unlock_iothread();
    }
}

void icount_process_data(CPUState *cpu)
{
    /* Account for executed instructions */
    icount_update(cpu);

    /* Reset the counters */
    cpu->neg.icount_decr.u16.low = 0;
    cpu->icount_extra = 0;
    cpu->icount_budget = 0;

    replay_account_executed_instructions();

    replay_mutex_unlock();
}

void icount_handle_interrupt(CPUState *cpu, int mask)
{
    int old_mask = cpu->interrupt_request;

    tcg_handle_interrupt(cpu, mask);
    if (qemu_cpu_is_self(cpu) &&
        !cpu->neg.can_do_io
        && (mask & ~old_mask) != 0) {
        cpu_abort(cpu, "Raised interrupt while not in I/O function");
    }
}

/*
 * S3-5 known risk (this note sits at the end of the file, after the code):
 * an AioContext that holds a QEMU_CLOCK_VIRTUAL timer (iothread, block throttling) would not be woken by the changed notify path.
 * hw, target, accel and system hold none; util and block were not searched in S3 (a later static search found
 * none reachable in the recipe configuration; qcow2 cache-clean-interval, qed, throttle groups and qtest block accounting can add one).
 * Identity on six recipes and the 10 s demos is evidence, not proof; a device that adds such a timer needs a re-check or the kill switch OURS_S3_NO_ICOUNT_NOTIFY=0.
 */
