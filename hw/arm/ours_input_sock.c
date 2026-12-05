/* Input socket for interactive demo runs: a local UNIX-domain socket that applies knob and crown commands inside the emulator.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION H73 (EMU-ONLY, host-only, default off). Nothing here exists unless the environment has a non-empty OURS_INPUT_SOCK=<path>
 * (a live run), OURS_INPUT_REPLAY=<press log> (a replay run, no socket), OURS_SCENARIO=<file> (a scenario, no socket needed) or OURS_INPUT_TICK_MS=<n> (the tick carrier, see below): with all four
 * unset or empty the init function is not registered, no timer, no fd, no thread, no file, and the round hook pointer stays NULL.
 *
 * Two carriers (how a queued command reaches the guest):
 *
 *   HOOK (default, needs -icount): the command is applied by a function the round-robin vCPU loop calls at the start of every round
 *   (icount_handle_deadline, BQL held, between slices, right after the virtual-clock timers that are due have run). The module arms NO timer, so
 *   the set of virtual-clock deadlines, and with it the slice schedule of the machine, is exactly the one of a run without the socket. Why this
 *   matters (OBS): a virtual-clock timer of our own, even one that does nothing, changes the
 *   guest-visible timing, because every extra deadline cuts the icount slices and the cpus share them round-robin. The press log records the
 *   virtual time and the ROUND NUMBER at which each event was applied; a replay run (OURS_INPUT_REPLAY=<log>, no socket) applies the same events
 *   at the same rounds through the same hook, again without a timer, and checks the virtual time of every one (a mismatch is reported as a
 *   desync and the event is applied anyway). The arrival time of a command is host-timing dependent and is used for nothing.
 *
 *   TICK (OURS_INPUT_TICK_MS=<n>, or the fallback when the run has no -icount): ONE virtual-clock timer ticks every n ms (default 10) of virtual
 *   time, armed at machine init and re-armed only from its own callback. A command is applied at the next tick and logged with the tick time.
 *   OBS: the armed timer changes the guest-visible timing (the run is deterministic, but it is not the run without
 *   the socket), so the S4 snapshot key carries the tick (ours_input_tick_key); a tick log is not replayed by OURS_INPUT_REPLAY: send its
 *   commands again, as a script, with the same tick. Under -icount it is meant for comparison only.
 *
 * Knob: `knob +1` / `knob -1` is ONE CLICK of the current step (counts per click; it starts as OURS_INPUT_KNOB_STEP, default 400); it is not
 * one count. `knob step <n>` changes the step (answered at once: "ok step=<n>"; the new value is what `hello` reports as knob_step and what later
 * clicks use; a click already queued keeps the counts it was queued with). `knob +<n>` / `knob -<n>` (n >= 2) sends n counts as one gesture whatever the
 * step is: n <= 2047 is one sample, a larger n is several samples of at most 2047 (the 12-bit delta) applied in the same round in order, answered once
 * after the last one with "ok <ns>"; to send exactly one count use `knob step 1` and then `knob +1`. The press log holds the counts of every sample,
 * so a replay needs no step; a step change is logged as a comment line that readers skip. The knob sensor model queues only 16 samples (OTS_MAXQ) and drops
 * the rest; a sample it drops is NOT logged as applied: the press log gets the comment line "# knob sample dropped (sensor queue full) <x> <y> at virtual
 * <ns> ns, round <r>" instead of the knob event line, the client still gets its "ok <ns>", and a replay (which skips comments) is the same run.
 *
 * Scenarios (OURS_SCENARIO=<file>, docs/scenarios.md): a third source of events, beside the socket and the replay. The file says "when event X, do
 * input Y"; X is a generic machine event (LCDC frame number, virtual time, GPIO line level or edge, CPU bus access to a window the user names), Y is
 * what the socket commands do. The engine (hw/arm/ours_scn_core.h) is polled by the same carrier (round hook or tick) and queues its actions
 * into the same pending queue, so a scenario run writes the same press log and can be replayed with OURS_INPUT_REPLAY. HARNESS ASSUMPTIONS H79 to H84
 * (when actions apply, what a bus access is, GPIO levels, frames, finishing, what a scenario input is not) are written out in docs/scenarios.md.
 *
 * Protocol and format: hw/arm/ours_input_parse.h. One command in flight per client (the reply is sent when the
 * command is applied, "ok <ns>"), several clients allowed (at most IS_MAXCLIENTS), commands before the machine runs are refused.
 * Fold / unfold: NOT IMPLEMENTED (the machine has no fold or hall sensor model); answered with an error. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "sysemu/sysemu.h"
#include "sysemu/runstate.h"
#include "sysemu/cpu-timers.h"
#include <sys/un.h>
#include <sys/stat.h>
#include "ours_live.h"
#include "ours_input_parse.h"
#include "ours_scn_core.h"

#define IS_MAXCLIENTS 8
#define IS_FIFO 16
#define IS_MAXPEND 64
#define IS_OUTBUF 512
#define IS_VERSION 1
#define IS_MAXREPLAY 100000

typedef struct {
    int64_t due;            /* earliest time at which the event may apply; 0 = at the next tick / round */
    char kind;              /* 'k' knob sample, 'd' crown down, 'u' crown up */
    int a, b;               /* knob X, Y */
    int64_t hold;           /* for a 'd': schedule the matching 'u' this many ns later (> 0), 0 = none */
    uint64_t cid;           /* client to answer when this event applies, 0 = nobody */
    int64_t t_first;        /* a release edge that ends a press / long press: the time of the press (reported as the first number of the reply) */
    char why[72];           /* the command text, for the log comment */
} IsEv;

typedef struct {
    int fd;                 /* -1 = slot free */
    uint64_t id;
    IcLineBuf lb;
    char fifo[IS_FIFO][IC_MAXLINE + 1];
    int fifo_st[IS_FIFO];   /* IcLineStatus of each queued line */
    int fifo_n;
    bool busy;              /* a queued command of this client has not been applied yet: later lines wait */
} IsClient;

static struct {
    bool on;
    bool tick_carrier;      /* false = the round hook, true = the own virtual-clock timer */
    int64_t tick_ns, next_tick_ns, tap_ns, long_ns;
    int64_t grid_ns;        /* rounding grid of a hold time: the tick, or 1 ns with the hook */
    int knob_step;
    QEMUTimer *timer;
    int listen_fd;
    char *path;
    dev_t sock_dev;
    ino_t sock_ino;
    FILE *log;
    IsClient cl[IS_MAXCLIENTS];
    uint64_t next_cid;
    IsEv pend[IS_MAXPEND];
    int npend;
    uint64_t n_applied;
    uint64_t round;         /* calls of the round hook so far (hook carrier) */
    IcLogEv *rep;           /* replay events (OURS_INPUT_REPLAY) */
    int nrep, rp;
    uint64_t desync;
    bool scn_on;            /* OURS_SCENARIO: the engine below is armed */
    uint64_t scn_skipped;   /* scenario actions that needed a device the machine does not have */
    int scn_blk_n;
    const void *scn_blk[SC_NBLOCK];
} is;

static Scn scn;

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    char *end;
    long v;

    if (!e || !*e) {
        return def;
    }
    v = strtol(e, &end, 10);
    if (*end || v < lo || v > hi) {
        error_report("input-sock: %s=%s is not an integer in %d..%d", name, e, lo, hi);
        exit(1);
    }
    return (int)v;
}

static bool env_set(const char *name)
{
    const char *e = getenv(name);

    return e && *e;
}

/* ---- replies ---- */

static void client_close(IsClient *c)
{
    if (c->fd < 0) {
        return;
    }
    qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
    close(c->fd);
    c->fd = -1;
    c->fifo_n = 0;
    c->busy = false;
}

static void client_reply(IsClient *c, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void client_reply(IsClient *c, const char *fmt, ...)
{
    char out[IS_OUTBUF];
    va_list ap;
    int n;
    ssize_t w;

    if (c->fd < 0) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(out, sizeof(out) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(out) - 2) {
        n = sizeof(out) - 2;
    }
    out[n++] = '\n';
    w = write(c->fd, out, n);
    if (w != n) {           /* a client that does not read its replies is dropped: the guest is not affected */
        client_close(c);
    }
}

/* ---- the queue and the carriers ---- */

static IsClient *client_by_id(uint64_t id)
{
    for (int i = 0; id && i < IS_MAXCLIENTS; i++) {
        if (is.cl[i].fd >= 0 && is.cl[i].id == id) {
            return &is.cl[i];
        }
    }
    return NULL;
}

static bool pend_add(const IsEv *e)
{
    int i;

    if (is.npend >= IS_MAXPEND) {
        return false;
    }
    for (i = is.npend; i > 0 && is.pend[i - 1].due > e->due; i--) {
        is.pend[i] = is.pend[i - 1];
    }
    is.pend[i] = *e;
    is.npend++;
    return true;
}

static void log_event(int64_t at, const IsEv *e)
{
    char line[160];

    if (!is.log) {
        return;
    }
    ic_log_line(line, sizeof(line), at, is.round, e->kind, e->a, e->b, e->why);
    fputs(line, is.log);
    fflush(is.log);
}

/* A knob sample the sensor model dropped: a comment line instead of the event line, see ic_log_drop_comment. */
static void log_drop_comment(int64_t at, const IsEv *e)
{
    char line[160];

    if (!is.log) {
        return;
    }
    ic_log_drop_comment(line, sizeof(line), at, is.round, e->a, e->b);
    fputs(line, is.log);
    fflush(is.log);
}

static void log_step_comment(int old_step, int new_step)
{
    char line[160];

    if (!is.log) {
        return;
    }
    ic_log_step_comment(line, sizeof(line), qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), is.round, old_step, new_step);
    fputs(line, is.log);
    fflush(is.log);
}

/* true = the event reached the device; false = a knob sample the sensor model dropped (its sample queue was full) */
static bool inject(char kind, int a, int b)
{
    if (kind == 'k') {
        return ours_knob_inject(a, b);
    }
    ours_crown_inject(kind == 'd');
    return true;
}

static void client_run(IsClient *c);

/* Apply every queued event that is due at time t (the tick time, or the virtual time of this round). */
static void apply_due(int64_t t)
{
    uint64_t resume[IS_MAXCLIENTS];
    int nres = 0;

    while (is.npend && is.pend[0].due <= t) {
        IsEv e = is.pend[0];

        memmove(is.pend, is.pend + 1, (size_t)(--is.npend) * sizeof(IsEv));
        if (inject(e.kind, e.a, e.b)) {
            is.n_applied++;
            log_event(t, &e);
        } else {
            log_drop_comment(t, &e);        /* dropped by the sensor model: not applied, not an event line, so a replay does not inject it */
        }
        if (e.kind == 'd' && e.hold > 0) {
            /* the release edge of a press / long press carries the client: it is answered when the press is over, "ok <down ns> <up ns>" */
            IsEv up = { .due = t + ic_ceil_tick(e.hold, is.grid_ns), .kind = 'u', .cid = e.cid, .t_first = t };
            snprintf(up.why, sizeof(up.why), "%s release", e.why);
            e.cid = 0;
            if (!pend_add(&up)) {
                /* unreachable: the queue limit leaves room for the pair (checked when the command was queued) */
                error_report("input-sock: internal: no room for the release edge");
            }
        }
        if (e.cid) {
            IsClient *c = client_by_id(e.cid);
            if (c) {
                if (e.t_first) {
                    client_reply(c, "ok %" PRId64 " %" PRId64, e.t_first, t);
                } else {
                    client_reply(c, "ok %" PRId64, t);
                }
                if (c->fd >= 0) {
                    c->busy = false;
                    if (nres < IS_MAXCLIENTS) {
                        resume[nres++] = c->id;
                    }
                }
            }
        }
    }
    /* clients whose next lines were waiting run after the loop: their events get due 0 and apply at the NEXT tick / round */
    for (int i = 0; i < nres; i++) {
        IsClient *c = client_by_id(resume[i]);
        if (c) {
            client_run(c);
        }
    }
}

/* ---- scenario glue ---- */

static void scn_comment(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void scn_comment(const char *fmt, ...)
{
    char line[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    fprintf(stderr, "input-sock: %s\n", line);
    if (is.log) {
        fprintf(is.log, "# %s\n", line);
        fflush(is.log);
    }
}

static void scn_note(void *ctx, int what, const ScStep *st, int64_t now, bool late)
{
    char trig[96];

    if (what == 0) {
        sc_trigger_text(st, trig, sizeof(trig));
        scn_comment("scn %s fired by %s at virtual %" PRId64 " ns, round %" PRIu64 "%s", st->id, trig, now, is.round, late ? ", late (armed after the number had passed)" : "");
    } else {
        scn_comment("scn %s done at virtual %" PRId64 " ns", st->id, now);
    }
}

static void scn_skip(const ScStep *st, const ScAct *a, const char *why)
{
    is.scn_skipped++;
    scn_comment("scn %s: action %d skipped (%s)", st->id, (int)(a - st->act), why);
}

static bool scn_emit(void *ctx, const ScStep *st, int idx, const ScAct *a, int64_t due)
{
    IsEv e = { .due = due };
    int total, sign, ns;

    switch (a->kind) {
    case SA_CHIP_RESET:
    case SA_CHIP_RESET_ZERO: {
        char who[48];

        snprintf(who, sizeof(who), "scn %s chip-reset", st->id);
        switch (ours_chip_reset_action((uint32_t)a->arg, a->kind == SA_CHIP_RESET_ZERO, who)) {
        case OURS_CR_ACTION_OFF:
            scn_skip(st, a, "chip-reset trap off, OURS_CHIP_RESET is not set");
            break;
        case OURS_CR_ACTION_DROPPED:
            scn_comment("scn %s: chip-reset dropped at virtual %" PRId64 " ns: a reset is already pending", st->id,
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            break;
        case OURS_CR_ACTION_REQUESTED:
            scn_comment("scn %s: chip-reset requested at virtual %" PRId64 " ns", st->id, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            break;
        }
        return true;
    }
    case SA_KNOB_STEP:
        log_step_comment(is.knob_step, a->arg);
        is.knob_step = a->arg;
        return true;
    case SA_KNOB_CLICK:
    case SA_KNOB_COUNTS:
        if (!ours_knob_present()) {
            scn_skip(st, a, "no knob device, OURS_KNOB is not set");
            return true;
        }
        total = a->arg < 0 ? -a->arg : a->arg;
        sign = a->arg < 0 ? -1 : 1;
        ns = a->kind == SA_KNOB_CLICK ? 1 : ic_knob_nsamples(total);
        if (is.npend + ns > IS_MAXPEND) {
            return false;                   /* all samples or none: offered again at the next poll */
        }
        for (int i = 0; i < ns; i++) {
            e.kind = 'k';
            e.a = a->kind == SA_KNOB_CLICK ? a->arg * is.knob_step : sign * ic_knob_sample(total, i);
            if (a->kind == SA_KNOB_CLICK) {
                snprintf(e.why, sizeof(e.why), "scn %s knob %+d", st->id, a->arg);
            } else {
                snprintf(e.why, sizeof(e.why), "scn %s counts %+d part %d/%d", st->id, a->arg, i + 1, ns);
            }
            if (!pend_add(&e)) {
                error_report("input-sock: internal: no room for a scenario knob sample");
            }
        }
        return true;
    default:
        break;
    }
    if (!ours_crown_present()) {
        scn_skip(st, a, "no crown device");
        return true;
    }
    if (is.npend + 2 > IS_MAXPEND) {
        return false;
    }
    e.kind = a->kind == SA_CROWN_UP ? 'u' : 'd';
    switch (a->kind) {
    case SA_CROWN_PRESS: e.hold = is.tap_ns; break;
    case SA_CROWN_LONG: e.hold = is.long_ns; break;
    case SA_CROWN_HOLD: e.hold = (int64_t)a->arg * 1000000; break;
    default: break;
    }
    snprintf(e.why, sizeof(e.why), "scn %s crown %s", st->id,
             a->kind == SA_CROWN_DOWN ? "down" : a->kind == SA_CROWN_UP ? "up" : a->kind == SA_CROWN_PRESS ? "press" : a->kind == SA_CROWN_LONG ? "long" : "hold");
    if (!pend_add(&e)) {
        error_report("input-sock: internal: no room for a scenario crown edge");
    }
    return true;
}

/* Poll the engine at virtual time now: the time triggers fire and the actions that are due go into the pending queue (the caller applies them). */
static void scn_poll(int64_t now)
{
    sc_poll(&scn, now, scn_emit, NULL);
}

/* ---- scenario events from the machine (all called with the BQL held; each returns at once when no scenario is armed) ---- */

/* The LCDC started frame number idx (its own 1-based counter; it keeps counting past the picture cap). */
void ours_scn_frame(unsigned idx)
{
    if (is.scn_on) {
        sc_ev_frame(&scn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), idx);
    }
}

/* A GPIO controller names itself once (block 0 = the main controller, 1 = the BTH core's own block when the machine has it). */
void ours_scn_register_gpio(const void *ctl, int block)
{
    if (block >= 0 && block < SC_NBLOCK) {
        is.scn_blk[block] = ctl;
    }
}

static int scn_block_of(const void *ctl)
{
    for (int b = 0; b < SC_NBLOCK; b++) {
        if (ctl && is.scn_blk[b] == ctl) {
            return b;
        }
    }
    return -1;
}

/* The board drove input line pin of controller ctl to level. */
void ours_scn_gpio_in(const void *ctl, unsigned pin, bool level)
{
    int b;

    if (is.scn_on && (b = scn_block_of(ctl)) >= 0) {
        sc_ev_gpio(&scn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), b, pin, false, level);
    }
}

/* The levels the controller's 32 lines of one bank present to the board after a register write; only lines that differ from what the engine saw last are reported. */
void ours_scn_gpio_out(const void *ctl, unsigned bank, uint32_t levels)
{
    int b;

    if (!is.scn_on || (b = scn_block_of(ctl)) < 0) {
        return;
    }
    for (unsigned i = 0; i < 32; i++) {
        unsigned pin = bank * 32 + i;
        bool lv = (levels >> i) & 1;

        if (pin < SC_NPIN && sc_gpio_level(&scn, b, pin, true) != (lv ? 2 : 1)) {
            sc_ev_gpio(&scn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), b, pin, true, lv);
        }
    }
}

/* A CPU load or store to a device region (accel/tcg/cputlb.c calls it for every access piece when a scenario has a bus trigger). */
static void scn_bus(int core, uint64_t addr, unsigned size, bool write, uint64_t val)
{
    if (is.scn_on) {
        sc_ev_bus(&scn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), core, addr, size, write, val);
    }
}

static void load_scenario(const char *path)
{
    gchar *text = NULL;
    gsize len = 0;
    GError *gerr = NULL;
    char perr[SC_ERRLEN];

    if (!g_file_get_contents(path, &text, &len, &gerr)) {
        error_report("input-sock: cannot read the scenario %s: %s", path, gerr->message);
        exit(1);
    }
    if (sc_parse(&scn, text, len, perr, sizeof(perr)) < 0) {
        error_report("input-sock: scenario %s: %s", path, perr);
        exit(1);
    }
    g_free(text);
    scn.note = scn_note;
}

/* HOOK carrier: called by the vCPU loop at the start of every round (BQL held, timers that are due have run). No timer is armed here. */
static void round_hook(void)
{
    int64_t now;

    is.round++;
    if (is.scn_on) {
        scn_poll(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    if (!is.npend && is.rp >= is.nrep) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    while (is.rp < is.nrep && is.rep[is.rp].round <= is.round) {
        const IcLogEv *r = &is.rep[is.rp++];

        if (r->round != is.round || r->ns != now) {
            is.desync++;
            error_report("input-sock: replay desync at event %d: the log has round %" PRIu64 " t=%" PRId64 " ns, this run is at round %" PRIu64
                         " t=%" PRId64 " ns (applied here)", is.rp, r->round, r->ns, is.round, now);
        }
        if (inject(r->kind, r->a, r->b)) {      /* a log of this build holds no dropped sample; an older log may, and the model drops it again */
            is.n_applied++;
        }
    }
    if (is.npend) {
        apply_due(now);
    }
}

/* TICK carrier: the own virtual-clock timer. */
static void tick_cb(void *opaque)
{
    int64_t t = is.next_tick_ns;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    is.next_tick_ns = t + is.tick_ns;
    if (now >= is.next_tick_ns) {
        /* the clock jumped (a loaded snapshot): stay on the tick grid, at the first boundary after now */
        is.next_tick_ns = ic_ceil_tick(now + 1, is.tick_ns);
    }
    timer_mod_ns(is.timer, is.next_tick_ns);
    if (is.scn_on) {
        scn_poll(t);
    }
    if (is.npend) {
        apply_due(t);
    }
}

/* S4 key (hw/arm/s4_snapshot.c): the tick carrier changes the guest-visible timing, so a snapshot saved with a tick of n ms loads only with the same
 * tick; NULL (no key pair at all) for a run without the module and for the hook carrier, which adds no deadline (OBS). */
const char *ours_input_tick_key(void)
{
    static char v[16];

    if (!is.on || !is.tick_carrier) {
        return NULL;
    }
    snprintf(v, sizeof(v), "%d", (int)(is.tick_ns / 1000000));
    return v;
}

/* ---- commands ---- */

static void cmd_event(IsClient *c, const IsEv *e)
{
    if (!pend_add(e)) {
        client_reply(c, "%s", IC_E_BUSY);
        return;
    }
    c->busy = true;
}

static void run_line(IsClient *c, const char *line, int status)
{
    IcCmd cmd;
    char err[64];
    IsEv e = { .cid = c->id };

    if (status == IC_LINE_OVERFLOW) {
        client_reply(c, "%s", IC_E_LINE_TOO_LONG);
        return;
    }
    if (status == IC_LINE_BADBYTE) {
        client_reply(c, "%s", IC_E_BAD_BYTE);
        return;
    }
    if (ic_parse(line, &cmd, err, sizeof(err)) < 0) {
        client_reply(c, "err %s", err);
        return;
    }
    switch (cmd.kind) {
    case IC_HELLO:
        client_reply(c, "ok ours-input v%d commands=hello,time,knob,crown,quit carrier=%s tick_ms=%d knob_step=%d tap_ms=%d long_ms=%d knob=%s "
                     "crown=%s not_implemented=fold,unfold", IS_VERSION, is.tick_carrier ? "tick" : "hook", (int)(is.tick_ns / 1000000),
                     is.knob_step, (int)(is.tap_ns / 1000000), (int)(is.long_ns / 1000000), ours_knob_present() ? "yes" : "no",
                     ours_crown_present() ? "yes" : "no");
        return;
    case IC_TIME:
        client_reply(c, "ok %" PRId64, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return;
    case IC_QUIT:
        client_reply(c, "ok bye");
        client_close(c);
        return;
    case IC_FOLD:
    case IC_UNFOLD:
        client_reply(c, "%s", IC_E_NOT_IMPL);
        return;
    case IC_KNOB_STEP:                  /* a setting, not an event: answered at once, works before the machine runs, needs no knob device */
        log_step_comment(is.knob_step, cmd.arg);
        is.knob_step = cmd.arg;
        client_reply(c, "ok step=%d", is.knob_step);
        return;
    default:
        break;
    }
    if (!runstate_is_running()) {
        client_reply(c, "%s", IC_E_NOT_RUNNING);
        return;
    }
    if (cmd.kind == IC_KNOB) {
        if (!ours_knob_present()) {
            client_reply(c, "%s", IC_E_NO_KNOB);
            return;
        }
        e.kind = 'k';
        e.a = cmd.arg * is.knob_step;
        snprintf(e.why, sizeof(e.why), "knob %+d", cmd.arg);
        cmd_event(c, &e);
        return;
    }
    if (cmd.kind == IC_KNOB_COUNTS) {
        int total = cmd.arg < 0 ? -cmd.arg : cmd.arg, sign = cmd.arg < 0 ? -1 : 1;
        int ns = ic_knob_nsamples(total);

        if (!ours_knob_present()) {
            client_reply(c, "%s", IC_E_NO_KNOB);
            return;
        }
        if (is.npend + ns > IS_MAXPEND) {          /* all samples or none: the queue never holds half a gesture */
            client_reply(c, "%s", IC_E_BUSY);
            return;
        }
        /* the samples have due 0 and pend_add keeps equal dues in arrival order, so they apply in this order, in one round; the client is answered
         * by the last one (the others have cid 0) */
        for (int i = 0; i < ns; i++) {
            e.kind = 'k';
            e.a = sign * ic_knob_sample(total, i);
            e.cid = i == ns - 1 ? c->id : 0;
            if (ns == 1) {
                snprintf(e.why, sizeof(e.why), "knob %+d", cmd.arg);
            } else {
                snprintf(e.why, sizeof(e.why), "knob %+d part %d/%d", cmd.arg, i + 1, ns);
            }
            if (!pend_add(&e)) {
                error_report("input-sock: internal: no room for sample %d of %d of a knob command", i + 1, ns);
            }
        }
        c->busy = true;
        return;
    }
    if (!ours_crown_present()) {
        client_reply(c, "%s", IC_E_NO_CROWN);
        return;
    }
    if (is.npend + 2 > IS_MAXPEND) {
        client_reply(c, "%s", IC_E_BUSY);
        return;
    }
    switch (cmd.kind) {
    case IC_CROWN_DOWN:  e.kind = 'd'; snprintf(e.why, sizeof(e.why), "crown down"); break;
    case IC_CROWN_UP:    e.kind = 'u'; snprintf(e.why, sizeof(e.why), "crown up"); break;
    case IC_CROWN_PRESS: e.kind = 'd'; e.hold = is.tap_ns; snprintf(e.why, sizeof(e.why), "crown press"); break;
    default:             e.kind = 'd'; e.hold = is.long_ns; snprintf(e.why, sizeof(e.why), "crown long"); break;
    }
    cmd_event(c, &e);
}

static void client_run(IsClient *c)
{
    while (c->fd >= 0 && !c->busy && c->fifo_n > 0) {
        char line[IC_MAXLINE + 1];
        int st = c->fifo_st[0];

        memcpy(line, c->fifo[0], sizeof(line));
        memmove(c->fifo[0], c->fifo[1], sizeof(c->fifo[0]) * (IS_FIFO - 1));
        memmove(&c->fifo_st[0], &c->fifo_st[1], sizeof(int) * (IS_FIFO - 1));
        c->fifo_n--;
        run_line(c, line, st);
    }
}

static void fifo_line(void *ctx, const char *line, int status)
{
    IsClient *c = ctx;

    if (c->fd < 0) {
        return;
    }
    if (c->fifo_n >= IS_FIFO) {
        client_reply(c, "%s", IC_E_TOO_MANY_PIPELINED);
        client_close(c);
        return;
    }
    memcpy(c->fifo[c->fifo_n], line, strlen(line) + 1);
    c->fifo_st[c->fifo_n] = status;
    c->fifo_n++;
}

static void client_read(void *opaque)
{
    IsClient *c = opaque;
    char buf[IC_MAXLINE + 1];
    ssize_t n = read(c->fd, buf, sizeof(buf));

    if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
        return;
    }
    if (n <= 0) {
        client_close(c);    /* disconnect: a partial line is discarded, queued commands still apply, nothing else happens */
        return;
    }
    ic_feed(&c->lb, buf, (size_t)n, fifo_line, c);
    client_run(c);
}

static void accept_cb(void *opaque)
{
    struct sockaddr_un sa;
    socklen_t sl = sizeof(sa);
    int fd = qemu_accept(is.listen_fd, (struct sockaddr *)&sa, &sl);
    IsClient *c = NULL;

    if (fd < 0) {
        return;
    }
    for (int i = 0; i < IS_MAXCLIENTS; i++) {
        if (is.cl[i].fd < 0) {
            c = &is.cl[i];
            break;
        }
    }
    if (!c) {
        ssize_t w = write(fd, IC_E_TOO_MANY_CLIENTS "\n", sizeof(IC_E_TOO_MANY_CLIENTS));
        (void)w;
        close(fd);
        return;
    }
    qemu_socket_try_set_nonblock(fd);
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->id = ++is.next_cid;
    qemu_set_fd_handler(fd, client_read, NULL, c);
}

/* ---- setup ---- */

/* At exit: remove the socket file, but only if the path still holds the very socket this process created (same device and inode, still a socket):
 * a file somebody put there meanwhile is left alone. */
static void sock_cleanup(void)
{
    struct stat st;

    if (is.path && is.listen_fd >= 0 && lstat(is.path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_dev == is.sock_dev && st.st_ino == is.sock_ino) {
        unlink(is.path);
    }
}

static void open_log(const char *base)
{
    const char *e = getenv("OURS_INPUT_LOG");
    char *p;

    if (e && !strcmp(e, "none")) {
        return;
    }
    p = (e && *e) ? g_strdup(e) : g_strdup_printf("%s.log", base);
    for (int k = 1; g_file_test(p, G_FILE_TEST_EXISTS); k++) {     /* never overwrite a press log: the old one becomes <log>.old<k> */
        char *old = g_strdup_printf("%s.old%d", p, k);
        if (!g_file_test(old, G_FILE_TEST_EXISTS)) {
            if (rename(p, old)) {
                error_report("input-sock: cannot move the old press log %s aside: %s", p, strerror(errno));
                exit(1);
            }
            g_free(old);
            break;
        }
        g_free(old);
    }
    is.log = fopen(p, "w");
    if (!is.log) {
        error_report("input-sock: cannot open the press log %s: %s", p, strerror(errno));
        exit(1);
    }
    {
        const char *ld = getenv("OURS_S4_LOAD");   /* a session started by a snapshot load: its rounds count from the load (a full-boot replay cannot match) */
        char hdr[256];

        ic_log_header(hdr, sizeof(hdr), is.tick_carrier, (int)(is.tick_ns / 1000000), is.knob_step, (int)(is.tap_ns / 1000000),
                      (int)(is.long_ns / 1000000), ld && *ld);
        fputs(hdr, is.log);
    }
    fprintf(is.log, "# columns: <virtual ns the event was applied at> <TAB> <round (0 = tick carrier)> <TAB> knob <TAB> X <TAB> Y | crown <TAB> d|u  # command\n");
    fflush(is.log);
    g_free(p);
}

/* The socket path: a stale socket of a dead run of this user is replaced; anything else at the path (a regular file, a symlink, a socket of another
 * user, a socket somebody listens on) is an error. A parent directory that others can write to (and that is not sticky) is refused: another user
 * could swap the path. Residual race, accepted: between the last lstat and the unlink the path can still change (needs write access to the folder). */
static void open_socket(const char *path)
{
    struct sockaddr_un sa;
    struct stat st;
    int fd;
    char *dir = g_path_get_dirname(path);

    if (strlen(path) >= sizeof(sa.sun_path)) {
        error_report("input-sock: socket path is %zu bytes, the limit is %zu", strlen(path), sizeof(sa.sun_path) - 1);
        exit(1);
    }
    if (stat(dir, &st) == 0 && (st.st_mode & (S_IWGRP | S_IWOTH)) && !(st.st_mode & S_ISVTX)) {
        error_report("input-sock: the folder %s is writable by other users (mode %o): another user could replace the socket; chmod go-w it",
                     dir, (unsigned)(st.st_mode & 07777));
        exit(1);
    }
    g_free(dir);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path));
    if (lstat(path, &st) == 0) {
        struct stat st2;
        int probe;

        if (!S_ISSOCK(st.st_mode)) {
            error_report("input-sock: %s exists and is not a socket", path);
            exit(1);
        }
        if (st.st_uid != geteuid()) {
            error_report("input-sock: %s is a socket of another user (uid %u), not replacing it", path, (unsigned)st.st_uid);
            exit(1);
        }
        probe = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0 && connect(probe, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            error_report("input-sock: %s is in use by another process", path);
            exit(1);
        }
        if (probe >= 0) {
            close(probe);
        }
        /* still the same stale socket (device, inode, type, owner) when we unlink it */
        if (lstat(path, &st2) || !S_ISSOCK(st2.st_mode) || st2.st_uid != geteuid() || st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
            error_report("input-sock: %s changed while it was being checked, not replacing it", path);
            exit(1);
        }
        unlink(path);       /* a stale socket file of a dead run */
    }
    fd = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error_report("input-sock: socket(): %s", strerror(errno));
        exit(1);
    }
    {
        mode_t old = umask(077);
        int rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
        int e = errno;

        umask(old);
        if (rc || listen(fd, 4)) {
            error_report("input-sock: bind or listen on %s: %s", path, strerror(rc ? e : errno));
            exit(1);
        }
    }
    if (chmod(path, 0600) || lstat(path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) {
        error_report("input-sock: cannot make %s owner-only (mode 0600): %s", path, strerror(errno));
        unlink(path);
        exit(1);
    }
    qemu_socket_try_set_nonblock(fd);
    is.listen_fd = fd;
    is.path = g_strdup(path);
    is.sock_dev = st.st_dev;
    is.sock_ino = st.st_ino;
    atexit(sock_cleanup);
    qemu_set_fd_handler(fd, accept_cb, NULL, NULL);
}

/* OURS_INPUT_REPLAY=<press log v2 of a hook-carrier live run>: read all events; they are applied by round_hook at the logged rounds. */
static void load_replay(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    int ln = 0;
    bool header = false;
    int fs;

    if (!f) {
        error_report("input-sock: cannot open the press log %s: %s", path, strerror(errno));
        exit(1);
    }
    while (fgets(line, sizeof(line), f)) {
        IcLogEv e;
        size_t n = strlen(line);
        int rc;

        ln++;
        if (n && line[n - 1] == '\n') {
            line[--n] = 0;
        } else if (n == sizeof(line) - 1) {
            error_report("input-sock: %s:%d: line too long", path, ln);
            exit(1);
        }
        if (!strncmp(line, "# ours-input-log ", 17)) {
            if (header || strncmp(line, "# ours-input-log v2 carrier=hook ", 33)) {
                error_report("input-sock: %s:%d: not a v2 hook-carrier press log header (a tick log is not replayed here: send its commands again as a script with the same tick)",
                             path, ln);
                exit(1);
            }
            fs = ic_header_from_snapshot(line);
            if (fs != 0) {
                error_report(fs > 0 ? "input-sock: %s:%d: this press log was recorded in a session started from an S4 snapshot (from_snapshot=1): its rounds count from the load, a full-boot replay cannot match"
                                    : "input-sock: %s:%d: unreadable from_snapshot field in the press log header", path, ln);
                exit(1);
            }
            header = true;
            continue;
        }
        rc = ic_parse_log_line(line, &e);
        if (rc < 0 || (rc == 0 && !header)) {
            error_report("input-sock: %s:%d: not a press-log line", path, ln);
            exit(1);
        }
        if (rc > 0) {
            continue;
        }
        if (is.nrep && (e.round < is.rep[is.nrep - 1].round || e.ns < is.rep[is.nrep - 1].ns)) {
            error_report("input-sock: %s:%d: events are not in order", path, ln);
            exit(1);
        }
        if (is.nrep >= IS_MAXREPLAY) {
            error_report("input-sock: %s: more than %d events", path, IS_MAXREPLAY);
            exit(1);
        }
        if (!(is.nrep & 1023)) {
            is.rep = g_realloc(is.rep, (size_t)(is.nrep + 1024) * sizeof(*is.rep));
        }
        is.rep[is.nrep++] = e;
    }
    fclose(f);
    if (!header) {
        error_report("input-sock: %s has no press-log header", path);
        exit(1);
    }
}

static void ours_input_init_done(Notifier *n, void *data)
{
    const char *sock = getenv("OURS_INPUT_SOCK"), *replay = getenv("OURS_INPUT_REPLAY"), *scn_path = getenv("OURS_SCENARIO");
    bool want_sock = sock && *sock, want_replay = replay && *replay, want_scn = scn_path && *scn_path;
    bool tick_set = env_set("OURS_INPUT_TICK_MS");
    const char *why;

    is.listen_fd = -1;
    for (int i = 0; i < IS_MAXCLIENTS; i++) {
        is.cl[i].fd = -1;
    }
    is.tap_ns = (int64_t)env_int("OURS_INPUT_TAP_MS", 200, 1, 10000) * 1000000;
    is.long_ns = (int64_t)env_int("OURS_INPUT_LONG_MS", 1800, 1, 20000) * 1000000;
    is.knob_step = env_int("OURS_INPUT_KNOB_STEP", 400, 1, IC_KNOB_STEP_MAX);
    if (want_sock && want_replay) {
        error_report("input-sock: OURS_INPUT_SOCK and OURS_INPUT_REPLAY are exclusive (a run is live or a replay)");
        exit(1);
    }
    if (want_scn && want_replay) {
        error_report("input-sock: OURS_SCENARIO and OURS_INPUT_REPLAY are exclusive (a replay applies the press log of a scenario run)");
        exit(1);
    }
    if (want_scn) {
        const char *s4 = getenv("OURS_S4");

        if (s4 && *s4 && strcmp(s4, "0")) {
            error_report("input-sock: OURS_SCENARIO is not supported together with OURS_S4 (a scenario run is a full boot)");
            exit(1);
        }
    }
    if (want_replay) {
        const char *s4 = getenv("OURS_S4");

        if (tick_set || !icount_enabled()) {
            error_report("input-sock: OURS_INPUT_REPLAY needs -icount and the hook carrier (OURS_INPUT_TICK_MS must be unset)");
            exit(1);
        }
        if (s4 && *s4 && strcmp(s4, "0")) {
            error_report("input-sock: OURS_INPUT_REPLAY is not supported together with OURS_S4 (a replay is a full boot)");
            exit(1);
        }
    }
    is.tick_carrier = tick_set || !icount_enabled();
    if (is.tick_carrier) {
        is.tick_ns = (int64_t)env_int("OURS_INPUT_TICK_MS", 10, 1, 1000) * 1000000;
        if (is.tick_ns % 1000000) {
            error_report("input-sock: the tick must be a whole number of ms");
            exit(1);
        }
        is.grid_ns = is.tick_ns;
        why = tick_set ? "tick carrier (OURS_INPUT_TICK_MS)" : "tick carrier (fallback: no -icount)";
    } else {
        is.grid_ns = 1;
        why = "hook carrier, no timer of its own";
    }
    if (want_scn) {
        load_scenario(scn_path);
    }
    if (want_sock) {
        open_socket(sock);
        open_log(is.path);
    } else if (want_scn) {
        open_log(scn_path);
    }
    if (want_replay) {
        load_replay(replay);
    }
    if (is.tick_carrier) {
        is.next_tick_ns = is.tick_ns;
        is.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tick_cb, NULL);
        timer_mod_ns(is.timer, is.next_tick_ns);
    } else {
        ours_input_round_hook = round_hook;
    }
    is.on = true;
    if (want_scn) {
        bool bus = false;

        for (int i = 0; i < scn.n; i++) {
            bus |= scn.st[i].tk == ST_BUS;
            if (scn.st[i].tk == ST_GPIO && !is.scn_blk[scn.st[i].block]) {
                char trig[96];

                sc_trigger_text(&scn.st[i], trig, sizeof(trig));
                error_report("input-sock: scenario step %d waits for '%s', but this machine has no GPIO controller block %d "
                             "(block 1 exists only with OURS_IMU and OURS_IMU_SAMPLES set on a machine with bth-real-boot=on); the step could never fire",
                             i + 1, trig, scn.st[i].block);
                exit(1);
            }
        }
        is.scn_on = true;
        sc_start(&scn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        if (bus) {
            ours_scn_bus_hook = scn_bus;
        }
    }
    fprintf(stderr, "input-sock: %s, %s, tick %d ms, knob step %d, tap %d ms, long %d ms (HARNESS ASSUMPTION H73)\n",
            want_sock ? "listening" : want_replay ? "replaying the press log" : want_scn ? "scenario only (no socket)" : "tick only (no socket)", why, (int)(is.tick_ns / 1000000),
            is.knob_step, (int)(is.tap_ns / 1000000), (int)(is.long_ns / 1000000));
    if (want_replay) {
        fprintf(stderr, "input-sock: replay: %d events\n", is.nrep);
    }
    if (want_scn) {
        fprintf(stderr, "input-sock: scenario: %d steps, bus trigger hook %s (HARNESS ASSUMPTIONS H79 to H84, docs/scenarios.md)\n", scn.n,
                ours_scn_bus_hook ? "on" : "off");
    }
}

static Notifier ours_input_notifier = { .notify = ours_input_init_done };

static void ours_input_register(void)
{
    if (!env_set("OURS_INPUT_SOCK") && !env_set("OURS_INPUT_TICK_MS") && !env_set("OURS_INPUT_REPLAY") && !env_set("OURS_SCENARIO")) {
        return;
    }
    qemu_add_machine_init_done_notifier(&ours_input_notifier);
}
type_init(ours_input_register)
