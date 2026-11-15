/*
 * Patch D (EMU-ONLY, off by default): non-perturbing executed-range logger.
 *
 * Environment (both must be set, otherwise nothing at all is compiled into any TB):
 *   OURS_COV=<file>       ranges and watch addresses (format below)
 *   OURS_COV_OUT=<file>   output (truncated at start, one line per event, flushed)
 *   OURS_COV_WATCH_MAX=n  default number of watch hits that are logged per watch entry (default 64)
 *
 * Input file, one entry per line, '#' starts a comment, fields separated by blanks/tabs:
 *   C <core> <cpu_index>                       core name -> vCPU index (default AP=0 CP=1 BTH=2)
 *   R <idx> <core> <start> <end> <tag> <role>  code range [start,end) in hex, <idx> = row index in the source table
 *   W <name> <core> <addr> [max] [m=<a>,<b>]   watch address (hex): log pc, lr, sp, r0-r3 at the first <max> hits;
 *                                              m= lists up to 2 guest addresses whose 32-bit word is logged too
 *                                              (only if the address is plain RAM; a device/ROM address is never read)
 * Output lines (tab separated):
 *   H  seq  t_ns  cpu  pc  ids         first reach of range(s) <ids> (comma list of <idx>) at instruction <pc>
 *   W  name n t_ns cpu pc lr sp r0 r1 r2 r3 [m0 m1]   a watch hit
 *   M  id|W:name  not logged: <reason> tb_pc rec_pc   (patch D4) a range (id = <idx>) or watch entry (W:<name>) whose
 *                                              hook was dropped because its TB was retried logger-free after a -2
 *                                              (reason: temps-restart, frame-restart, code-size-restart, other-restart);
 *                                              one line per range/watch entry (first time), never capped; the S line
 *                                              carries the counts.  A range with an M line and no H line is NOT "not
 *                                              reached": it could not be logged.
 *   E  seen total                       at normal exit
 *
 * Design (why it does not perturb the guest):
 *  - Everything happens at translation time (a match against the sorted ranges) and, only for matching
 *    instructions, in ONE helper call that the translator emits in front of the matching instruction.
 *    Nothing is added for other instructions.  No translator_io_start() (that ends the TB), no breakpoint, no
 *    TB split, no use of the OURS_PC_HOOK mechanism.  The TB boundaries, the instruction count of every TB
 *    and therefore icount are those of a run without OURS_COV, with two corrections (patch D2): the helper ops do
 *    not count toward the TB op limit, and a TB whose host code passes the 16-bit limit is retried without the
 *    logger (details and the third, only detected, channel at the end of this file).
 *  - The helper never reads a device and never calls qemu_clock_get_ns(): inside a TB can_do_io is false and
 *    icount_get() would also write the icount bookkeeping.  The time stamp comes from icount_peek_ns(), which
 *    only reads (see accel/tcg/icount-common.c).  Registers are read only in the watch helper (env->regs).
 *  - A range is matched per instruction: the first instruction of a TB in a range gets the helper, so "reached"
 *    means the vCPU got to that instruction (a conditional skip of the instruction itself, e.g. inside an IT
 *    block, still counts as reached; an exception raised by an earlier instruction of the TB does not).
 *  - Records are shared by all cores, because a TB can be shared by vCPUs that run the same physical code: the
 *    translator matches the union of the ranges, the helper filters by the executing vCPU's index.
 *  - After a range was seen, TBs translated later carry no helper for it, and a record whose ranges are all
 *    seen costs one load and compare in the helper.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "sysemu/cpu-timers.h"
#include "qemu/timer.h"
#include "qemu/rcu.h"
#include "ours_cov.h"
#include "ours_cov_append.h"
#include "exec/ours-cov.h"

bool ours_cov_on;
__thread bool ours_cov_suppress;
static __thread bool cov_tl_end_seen;   /* patch D3: arm_tr_tb_stop (ours_cov_tb_end) ran in the running attempt */
static __thread bool cov_tl_had_recs;   /* patch D3: the running or last translation attempt of this thread has emitted logger helper code */

#define COV_GRAN_SHIFT 8   /* prefilter granule: 256 bytes */

typedef struct CovRange {
    int idx;                 /* row index in the source table */
    int cpu;                 /* vCPU index of the core, -1 = any */
    uint32_t start, end;
    char tag[16], role[32];
    bool seen;
    bool missed;             /* patch D4: an M line was written for it (its TB was retried logger-free) */
    uint64_t seq;            /* first-hit order (1-based) */
    int64_t t_ns;
    int hit_cpu;
    uint32_t hit_pc;
} CovRange;

typedef struct CovWatch {
    char name[32];
    int cpu;
    uint32_t addr;
    unsigned max, n;
    bool missed;             /* patch D4: an M line was written for it */
    int nmem;
    uint32_t mem[2];
} CovWatch;

typedef struct CovRec CovRec;
struct CovRec {
    CovRec *next_in_tb;
    uint32_t pc;
    uint32_t insn_idx;       /* instructions of this TB before the matching one */
    uint32_t tb_insns;       /* total instructions of this TB (set at tb_stop) */
    int nids;
    int ids[16];             /* positions in cov_ranges[] */
    CovWatch *watch;         /* non-NULL: watch record */
};

/* patch D4: the records of the running translation attempt of this thread, newest first (the attempt's own list: a fresh list
 * per attempt; records are never freed); what the logger-free retry drops when the attempt raises -2 */
static __thread CovRec *cov_tl_attempt_recs;

static CovRange *cov_ranges;
static int cov_nranges;
static CovWatch *cov_watches;
static int cov_nwatches;
static uint8_t *cov_bitmap;  /* 1 bit per 256-byte granule of the 32-bit space */
static FILE *cov_out;
static QemuMutex cov_lock;
static uint64_t cov_seq;
static int cov_seen_count;
/* Patch D2 detector counters (under cov_lock): events in which patch D alone would have changed a TB */
static uint64_t cov_n_tb_recs;        /* translation attempts that carried logger helpers */
static uint64_t cov_n_ops_avoided;    /* op-limit cut that would have come earlier with the logger's ops counted */
static uint64_t cov_n_restart;        /* -2 of an attempt that carried logger helpers (any source; the next three split it) */
static uint64_t cov_n_restart_temps;  /* ... of which raised by tcg_temp_alloc (TCG_MAX_TEMPS) during the translation (patch D3) */
static uint64_t cov_n_restart_frame;  /* ... of which frame exhaustion during code generation */
static uint64_t cov_n_restart_other;  /* ... of which neither of those nor the code size limit (relocation, label/pool finalize) */
static uint64_t cov_n_restart_pre_end; /* ... of which raised before arm_tr_tb_stop ran (during the translation): the case D2 missed (D1) */
static uint64_t cov_n_flush;          /* code buffer full, flush */
static int cov_n_miss_ranges;         /* patch D4: ranges with an M line (hook dropped by a logger-free retry) */
static int cov_n_miss_watches;        /* patch D4: watch entries with an M line */
static uint64_t cov_n_x_lines;

static struct { char name[16]; int cpu; } cov_cores[8] = {
    { "AP", 0 }, { "CP", 1 }, { "BTH", 2 },
};
static int cov_ncores = 3;

static int cov_core_cpu(const char *name)
{
    for (int i = 0; i < cov_ncores; i++) {
        if (!strcmp(cov_cores[i].name, name)) {
            return cov_cores[i].cpu;
        }
    }
    return -1;
}

static void cov_mark_bitmap(uint32_t start, uint32_t end)
{
    uint64_t g0 = start >> COV_GRAN_SHIFT;
    uint64_t g1 = ((uint64_t)end - 1) >> COV_GRAN_SHIFT;

    for (uint64_t g = g0; g <= g1; g++) {
        cov_bitmap[g >> 3] |= 1u << (g & 7);
    }
}

static void cov_atexit(void)
{
    if (cov_out) {
        int unseen = 0;

        for (int i = 0; i < cov_nranges; i++) {
            unseen += cov_ranges[i].missed && !cov_ranges[i].seen;
        }
        fprintf(cov_out, "S\ttbs_with_helpers=%" PRIu64 "\tops_cut_avoided=%" PRIu64
                "\tcode_restart=%" PRIu64 "\tbuffer_flush=%" PRIu64 "\tevents=%" PRIu64 "\tnofix=%d"
                "\trestart_temps=%" PRIu64 "\trestart_frame=%" PRIu64 "\trestart_other=%" PRIu64
                "\trestart_pre_tb_stop=%" PRIu64
                "\tmiss_ranges=%d\tmiss_watches=%d\tcounted_misses=%d\tmiss_ranges_unseen_at_exit=%d\n",
                cov_n_tb_recs, cov_n_ops_avoided, cov_n_restart, cov_n_flush,
                cov_n_ops_avoided + cov_n_restart + cov_n_flush, ours_cov_nofix,
                cov_n_restart_temps, cov_n_restart_frame, cov_n_restart_other, cov_n_restart_pre_end,
                cov_n_miss_ranges, cov_n_miss_watches, cov_n_miss_ranges + cov_n_miss_watches, unseen);
        fprintf(cov_out, "E\t%d\t%d\n", cov_seen_count, cov_nranges);
        fflush(cov_out);
    }
}

static void __attribute__((constructor)) ours_cov_init(void)
{
    const char *in = getenv("OURS_COV");
    const char *out = getenv("OURS_COV_OUT");
    const char *wm = getenv("OURS_COV_WATCH_MAX");
    unsigned wmax = wm ? strtoul(wm, NULL, 0) : 64;
    char line[1024];
    int nr = 0, nw = 0;
    FILE *f;

    if (!in || !*in || !out || !*out) {
        return;
    }
    f = fopen(in, "r");
    if (!f) {
        fprintf(stderr, "ours-cov: cannot open OURS_COV file\n");
        return;
    }
    /* pass 1: count */
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'R') {
            nr++;
        } else if (line[0] == 'W') {
            nw++;
        }
    }
    rewind(f);
    cov_ranges = calloc(nr ? nr : 1, sizeof(CovRange));
    cov_watches = calloc(nw ? nw : 1, sizeof(CovWatch));
    cov_bitmap = calloc(1u << (32 - COV_GRAN_SHIFT - 3), 1);
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'C') {
            char name[16]; int cpu;
            if (sscanf(line, "C %15s %d", name, &cpu) == 2) {
                int k = 0;
                for (; k < cov_ncores; k++) {
                    if (!strcmp(cov_cores[k].name, name)) {
                        cov_cores[k].cpu = cpu;
                        break;
                    }
                }
                if (k == cov_ncores && cov_ncores < 8) {
                    snprintf(cov_cores[cov_ncores].name, sizeof(cov_cores[0].name), "%s", name);
                    cov_cores[cov_ncores++].cpu = cpu;
                }
            }
        }
    }
    rewind(f);
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'R') {
            char core[16] = "", tag[16] = "", role[32] = "";
            unsigned idx, s, e;
            CovRange *r = &cov_ranges[cov_nranges];
            if (sscanf(line, "R %u %15s %x %x %15s %31s", &idx, core, &s, &e, tag, role) >= 4 && e > s) {
                r->idx = idx;
                r->cpu = cov_core_cpu(core);
                r->start = s;
                r->end = e;
                snprintf(r->tag, sizeof(r->tag), "%s", tag);
                snprintf(r->role, sizeof(r->role), "%s", role);
                cov_mark_bitmap(s, e);
                cov_nranges++;
            }
        } else if (line[0] == 'W') {
            char name[32] = "", core[16] = "", rest[256] = "";
            unsigned a, mx = wmax;
            CovWatch *w = &cov_watches[cov_nwatches];
            int n = sscanf(line, "W %31s %15s %x %u %255s", name, core, &a, &mx, rest);
            if (n >= 3) {
                snprintf(w->name, sizeof(w->name), "%s", name);
                w->cpu = cov_core_cpu(core);
                w->addr = a & ~1u;
                w->max = (n >= 4) ? mx : wmax;
                const char *m = strstr(line, "m=");
                if (m) {
                    m += 2;
                    while (w->nmem < 2) {
                        char *end;
                        unsigned long v = strtoul(m, &end, 16);
                        if (end == m) {
                            break;
                        }
                        w->mem[w->nmem++] = (uint32_t)v;
                        m = (*end == ',') ? end + 1 : end;
                    }
                }
                cov_mark_bitmap(w->addr, w->addr + 2);
                cov_nwatches++;
            }
        }
    }
    fclose(f);
    cov_out = fopen(out, "w");
    if (!cov_out) {
        fprintf(stderr, "ours-cov: cannot open OURS_COV_OUT file\n");
        return;
    }
    qemu_mutex_init(&cov_lock);
    fprintf(cov_out, "# ours-cov v1 ranges=%d watches=%d\n", cov_nranges, cov_nwatches);
    fflush(cov_out);
    atexit(cov_atexit);
    ours_cov_on = true;
}

bool ours_cov_candidate(uint32_t pc)
{
    return (cov_bitmap[pc >> (COV_GRAN_SHIFT + 3)] >> ((pc >> COV_GRAN_SHIFT) & 7)) & 1;
}

void *ours_cov_new_hit_rec(void **tb_list, uint32_t pc, uint32_t insn_idx)
{
    CovRec *r = NULL;

    for (int i = 0; i < cov_nranges; i++) {
        CovRange *g = &cov_ranges[i];
        bool dup = false;

        if (pc < g->start || pc >= g->end || g->seen) {
            continue;
        }
        /* an earlier instruction of this TB already carries this range */
        for (CovRec *o = *tb_list; o; o = o->next_in_tb) {
            for (int k = 0; k < o->nids; k++) {
                dup |= o->ids[k] == i;
            }
        }
        if (dup) {
            continue;
        }
        if (!r) {
            r = g_new0(CovRec, 1);
            r->pc = pc;
            r->insn_idx = insn_idx;
        }
        if (r->nids < 16) {
            r->ids[r->nids++] = i;
        }
    }
    if (r) {
        r->next_in_tb = *tb_list;
        *tb_list = r;
    }
    return r;
}

void *ours_cov_new_watch_rec(void **tb_list, uint32_t pc, uint32_t insn_idx, int idx)
{
    int n = 0;

    for (int i = 0; i < cov_nwatches; i++) {
        if (cov_watches[i].addr != pc) {
            continue;
        }
        if (n++ == idx) {
            CovRec *r = g_new0(CovRec, 1);
            r->pc = pc;
            r->insn_idx = insn_idx;
            r->watch = &cov_watches[i];
            r->next_in_tb = *tb_list;
            *tb_list = r;
            return r;
        }
    }
    return NULL;
}

void ours_cov_tb_end(void *tb_list, uint32_t tb_insns)
{
    cov_tl_end_seen = true;
    if (ours_cov_nofix & 4) {
        cov_tl_had_recs = tb_list != NULL;      /* D2 behaviour (test diagnostic): the flag is only known here, after the translation */
    }
    if (tb_list) {
        qemu_mutex_lock(&cov_lock);
        cov_n_tb_recs++;
        qemu_mutex_unlock(&cov_lock);
    }
    for (CovRec *r = tb_list; r; r = r->next_in_tb) {
        r->tb_insns = tb_insns;
    }
}

/* virtual time (ns) when the vCPU is about to run instruction r->insn_idx of the TB; never writes timer state */
static int64_t cov_now_ns(CPUState *cs, CovRec *r)
{
    if (icount_enabled()) {
        /* the TB-start sub already counted all tb_insns; the instructions from insn_idx on have not run yet */
        return icount_peek_ns(cs, (int64_t)r->tb_insns - (int64_t)r->insn_idx);
    }
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

void HELPER(ours_cov_hit)(CPUARMState *env, void *opaque)
{
    CovRec *r = opaque;
    CPUState *cs = env_cpu(env);
    bool todo = false;

    for (int i = 0; i < r->nids; i++) {
        CovRange *g = &cov_ranges[r->ids[i]];
        if (!qatomic_read(&g->seen) && (g->cpu < 0 || g->cpu == cs->cpu_index)) {
            todo = true;
        }
    }
    if (!todo) {
        return;
    }
    qemu_mutex_lock(&cov_lock);
    {
        char ids[256] = "";
        size_t used = 0;
        int newly = 0;
        int64_t t = cov_now_ns(cs, r);

        for (int i = 0; i < r->nids; i++) {
            CovRange *g = &cov_ranges[r->ids[i]];
            if (g->seen || (g->cpu >= 0 && g->cpu != cs->cpu_index)) {
                continue;
            }
            g->seq = ++cov_seq;
            g->t_ns = t;
            g->hit_cpu = cs->cpu_index;
            g->hit_pc = r->pc;
            qatomic_set(&g->seen, true);
            cov_seen_count++;
            used = cov_appendf(ids, sizeof(ids), used, "%s%d:%" PRIu64, newly ? "," : "", g->idx, g->seq);
            newly++;
        }
        if (newly) {
            fprintf(cov_out, "H\t%" PRIu64 "\t%" PRId64 "\t%d\t0x%08x\t%s\n",
                    cov_seq, t, cs->cpu_index, r->pc, ids);
            fflush(cov_out);
        }
    }
    qemu_mutex_unlock(&cov_lock);
}

/* read a 32-bit word only if the address is plain RAM in the vCPU's address space; no device, no ROM-device read */
static bool cov_peek_ram32(CPUState *cs, uint32_t addr, uint32_t *out)
{
    bool ok = false;

    RCU_READ_LOCK_GUARD();
    {
        hwaddr xlat, len = 4;
        MemoryRegion *mr = address_space_translate(cs->as, addr, &xlat, &len, false,
                                                   MEMTXATTRS_UNSPECIFIED);
        if (mr && len >= 4 && memory_region_is_ram(mr) && !memory_region_is_romd(mr)) {
            uint32_t v = 0;
            ok = address_space_read(cs->as, addr, MEMTXATTRS_UNSPECIFIED, &v, 4) == MEMTX_OK;
            *out = le32_to_cpu(v);
        }
    }
    return ok;
}

void HELPER(ours_cov_watch)(CPUARMState *env, void *opaque)
{
    CovRec *r = opaque;
    CovWatch *w = r->watch;
    CPUState *cs = env_cpu(env);

    if (qatomic_read(&w->n) >= w->max || (w->cpu >= 0 && w->cpu != cs->cpu_index)) {
        return;
    }
    qemu_mutex_lock(&cov_lock);
    if (w->n < w->max) {
        char mem[64] = "";
        size_t used = 0;
        int64_t t = cov_now_ns(cs, r);

        w->n++;
        for (int i = 0; i < w->nmem; i++) {
            uint32_t v;
            if (cov_peek_ram32(cs, w->mem[i], &v)) {
                used = cov_appendf(mem, sizeof(mem), used, "\t%08x", v);
            } else {
                used = cov_appendf(mem, sizeof(mem), used, "\t--------");
            }
        }
        fprintf(cov_out, "W\t%s\t%u\t%" PRId64 "\t%d\t0x%08x\t0x%08x\t0x%08x\t0x%08x\t0x%08x\t0x%08x\t0x%08x%s\n",
                w->name, w->n, t, cs->cpu_index, r->pc, env->regs[14], env->regs[13],
                env->regs[0], env->regs[1], env->regs[2], env->regs[3], mem);
        fflush(cov_out);
    }
    qemu_mutex_unlock(&cov_lock);
}

/*
 * Patch D2/D3: detector and the corrections that keep the logger from changing where a TB is cut.
 *
 * What the logger can change in a TB (INF from translator.c, translate-all.c, tcg.c, checked by tests):
 *  1. op-count cut: its helper calls are TCG ops, tcg_op_buf_full() counts them.  Corrected by construction: translate.c
 *     measures the ops it adds (DisasContextBase.ours_extra_ops) and the translator's test subtracts them
 *     (tcg_op_buf_full_adj), so the guest instruction count of every TB is the one without the logger.
 *  2. a -2 (siglongjmp from tcg_raise_tb_overflow or return from tcg_gen_code; tb_gen_code then retries with half the
 *     instructions).  The logger's helpers add temps (every record is a constant temp), host code and frame use, so
 *     they can raise a -2 that the logger-free translation does not.  Sources: temp limit TCG_MAX_TEMPS and frame
 *     exhaustion (both raised DURING the translation or code generation), the 64 KiB code limit, relocation and
 *     label/pool finalize failures (in tcg_gen_code).  Corrected by construction for every source: when an attempt
 *     that had emitted a logger helper (ours_cov_note_helper_emitted, set before the first op of the helper) raises
 *     -2, the same attempt (same instruction limit) is repeated without the logger; from then on that TB is
 *     translated as the unmodified emulator translates it (ours_cov_suppress).  That TB loses its coverage hooks: a
 *     loud line says so.  An attempt that emitted no helper is the unmodified emulator's own attempt and halves as usual.
 *  3. code-buffer flush: the logger's code fills the buffer slightly faster; a flush ends the vCPU loop
 *     (EXCP_INTERRUPT).  Not correctable; only detected (any flush is reported loudly).
 * Each event is counted, the first one prints ONE line to stderr, the first 64 also print an X line to the cov output,
 * and the totals are in the S line at exit.
 *
 * What the counters mean (patch D3 wording): ops_cut_avoided = 0, code_restart = 0 and buffer_flush = 0 mean that in no
 * TB the logger's ops were what moved the op-count cut, no attempt that carried logger code raised a -2 of any source,
 * and the code buffer never filled with the logger on.  Then every TB of the run has the boundaries, instruction count
 * and retry sequence of the logger-free run, UNDER THESE ASSUMPTIONS (INF, not proved): the logger only adds ops, temps,
 * code and frame (so it cannot remove a -2 or a flush that the logger-free run has); the translator reads nothing else
 * the logger changes; the region switch of tcg_tb_alloc after a -1 (slice full) is not guest visible.  It does NOT cover
 * the run-time effects of the helper (reads icount_peek_ns and guest registers, takes a host mutex, writes a file;
 * checked only empirically by bit-identical runs) and nothing about host timing.
 */
static void cov_event(const char *kind, uint64_t pc, int a, int b)
{
    static bool loud_done;

    qemu_mutex_lock(&cov_lock);
    if (!loud_done) {
        loud_done = true;
        fprintf(stderr, "ours-cov: LOUD: first TB event '%s' at pc 0x%08" PRIx64
                " (%d, %d): the coverage logger touched TB sizing; see the S line of OURS_COV_OUT for the count\n",
                kind, pc, a, b);
        fflush(stderr);
    }
    if (cov_n_x_lines++ < 64) {
        fprintf(cov_out, "X\t%s\t0x%08" PRIx64 "\t%d\t%d\n", kind, pc, a, b);
        fflush(cov_out);
    }
    qemu_mutex_unlock(&cov_lock);
}

void ours_cov_tb_begin(void)
{
    ours_cov_suppress = false;
    cov_tl_had_recs = false;
    cov_tl_end_seen = false;
    cov_tl_attempt_recs = NULL;
    ours_tb_overflow_cause = 0;
}

void ours_cov_attempt_begin(void)
{
    if (!(ours_cov_nofix & 4)) {
        cov_tl_had_recs = false;
    }
    cov_tl_end_seen = false;
    cov_tl_attempt_recs = NULL;
    ours_tb_overflow_cause = 0;
}

void ours_cov_note_helper_emitted(void *rec)
{
    if (!(ours_cov_nofix & 4)) {
        cov_tl_had_recs = true;
    }
    /* rec was linked into the attempt's list (next_in_tb) when it was created: it is the newest record of the attempt */
    cov_tl_attempt_recs = rec;
}

/*
 * Patch D4: the logger-free retry drops every hook that the failed attempt emitted.  Write one M line per range / watch entry
 * that thereby could not be logged (first time only; a range that is already seen is not a miss), so that a later "not reached"
 * for it is not read as a negative.  The ranges are those of the records that the failed attempt emitted (cov_tl_attempt_recs).
 */
static void cov_report_misses(uint64_t tb_pc, const char *reason)
{
    qemu_mutex_lock(&cov_lock);
    for (CovRec *r = cov_tl_attempt_recs; r; r = r->next_in_tb) {
        if (r->watch) {
            CovWatch *w = r->watch;

            if (!w->missed && qatomic_read(&w->n) < w->max) {
                w->missed = true;
                cov_n_miss_watches++;
                fprintf(cov_out, "M\tW:%s\tnot logged: %s\t0x%08" PRIx64 "\t0x%08x\n", w->name, reason, tb_pc, r->pc);
            }
            continue;
        }
        for (int k = 0; k < r->nids; k++) {
            CovRange *g = &cov_ranges[r->ids[k]];

            if (!g->missed && !qatomic_read(&g->seen)) {
                g->missed = true;
                cov_n_miss_ranges++;
                fprintf(cov_out, "M\t%d\tnot logged: %s\t0x%08" PRIx64 "\t0x%08x\n", g->idx, reason, tb_pc, r->pc);
            }
        }
    }
    fflush(cov_out);
    qemu_mutex_unlock(&cov_lock);
}

bool ours_cov_tb_overflow(uint64_t pc, int attempt_max, int icount)
{
    const char *kind;
    const char *kinds[2][4] = {
        { "other-restart-corrected", "temps-restart-corrected", "frame-restart-corrected", "code-restart-corrected" },
        { "other-restart-NOT-corrected", "temps-restart-NOT-corrected", "frame-restart-NOT-corrected",
          "code-restart-NOT-corrected" },
    };
    static const char *const reasons[4] = { "other-restart", "temps-restart", "frame-restart", "code-size-restart" };
    int cause = ours_tb_overflow_cause;

    if (ours_cov_suppress || !cov_tl_had_recs) {
        return false;   /* the unmodified emulator overflows here too */
    }
    if (cause < 0 || cause > 3) {
        cause = 0;
    }
    kind = kinds[(ours_cov_nofix & 2) ? 1 : 0][cause];
    qemu_mutex_lock(&cov_lock);
    cov_n_restart++;
    if (cause == 1) {
        cov_n_restart_temps++;
    } else if (cause == 2) {
        cov_n_restart_frame++;
    } else if (cause == 0) {
        cov_n_restart_other++;
    }
    if (!cov_tl_end_seen) {
        cov_n_restart_pre_end++;    /* raised during the translation, before arm_tr_tb_stop: the -2 that D2 neither retried nor counted */
    }
    qemu_mutex_unlock(&cov_lock);
    cov_event(kind, pc, attempt_max, icount);
    if (ours_cov_nofix & 2) {
        return false;
    }
    cov_report_misses(pc, reasons[cause]);
    ours_cov_suppress = true;
    return true;
}

void ours_cov_note_ops_avoided(uint64_t pc, int num_insns)
{
    qemu_mutex_lock(&cov_lock);
    cov_n_ops_avoided++;
    qemu_mutex_unlock(&cov_lock);
    cov_event((ours_cov_nofix & 1) ? "ops-cut-NOT-corrected" : "ops-cut-corrected", pc, num_insns, 0);
}

void ours_cov_note_flush(uint64_t pc)
{
    qemu_mutex_lock(&cov_lock);
    cov_n_flush++;
    qemu_mutex_unlock(&cov_lock);
    cov_event("code-buffer-flush", pc, 0, 0);
}
