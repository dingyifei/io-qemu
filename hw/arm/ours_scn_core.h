/* Event-triggered scenarios: file parser and trigger engine, libc only.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why a header with no QEMU include: hw/arm/ours_input_sock.c and the host tests (tests/ours/run-scn-test.sh, ASan + UBSan) compile the same code.
 * The engine knows nothing about the machine. The machine glue (ours_input_sock.c) feeds it events (a frame started, a GPIO line changed, a bus
 * access happened, virtual time passed) and takes the actions it hands out; docs/scenarios.md is the user manual.
 *
 * File format: text, one statement per line, '#' starts a comment, words separated by spaces or tabs, keywords lowercase.
 *   ours-scenario v1                                   first statement
 *   set counts-per-degree <decimal>                    optional; needed before the first `rotate`
 *   step <id> [after <id>] when <trigger> [clauses] do <action> [; <action> ...]
 * Triggers:   frame <n>            the n-th LCDC frame start (1-based, the LCDC's own counter)
 *             frames <n>           n LCDC frame starts after the step was armed
 *             time <ms>            virtual time (ms since machine start) reaches ms
 *             elapsed <ms>         ms of virtual time after the step was armed
 *             gpio <pin> <in|out> <high|low|rise|fall> [block <0|1>] [count <n>]
 *             bus <rd|wr|rw> <addr> [len <n>] [core <n>] [value <v> [mask <m>]] [count <n>]
 * Clause for every trigger:  delay <ms>   the actions start this long (virtual) after the trigger.
 * Actions:    knob +1 | knob -1 | knob +<n> | knob -<n> | knob step <n>     (the input socket's commands, same meaning)
 *             crown down | up | press | long                                  (the input socket's commands, same meaning)
 *             crown hold <ms>      down now, up after ms
 *             counts +<n> | counts -<n>   exactly n knob counts (n = 1 allowed), one gesture
 *             rotate <degrees>     physical rotation: counts = round(degrees * counts-per-degree), one gesture
 *             wait <ms>            the next action starts this long after the previous one started
 *             chip-reset [bits <v> | zero]   a warm chip reset (needs OURS_CHIP_RESET=1; H90 in docs/scenarios.md): bits <v> ORs v into
 *                                  the application core's boot-mode word first, zero clears that word on every core after the reset
 * A step is armed when the scenario starts (no `after`) or when the step it names has finished (all its actions handed out and its last wait
 * over); it fires once, at the first event that matches its trigger while it is armed. Every number is plain decimal (addresses and values may
 * be 0x hex); a malformed file is refused whole with "line <n>: <reason>". Limits: SC_MAXSTEPS steps, SC_MAXACTS actions per step.
 *
 * Nothing in this file names a firmware, a release or a device address: every address, pin and time comes from the user's scenario file. */
#ifndef OURS_SCN_CORE_H
#define OURS_SCN_CORE_H

#include "ours_input_parse.h"

#define SC_MAXSTEPS 64
#define SC_MAXACTS 16
#define SC_IDLEN 24                 /* id buffer: 23 characters and the NUL */
#define SC_MAXTEXT 65536
#define SC_MAXLINE 511
#define SC_MAXWORDS 160
#define SC_ERRLEN 160
#define SC_MAXMS 86400000L          /* time, elapsed, delay: at most 24 h of virtual time */
#define SC_MAXWAIT_MS 600000L
#define SC_MAXHOLD_MS 20000L        /* crown hold: the same limit as OURS_INPUT_LONG_MS */
#define SC_MAXCOUNT 1000000L
#define SC_NBLOCK 2                 /* GPIO blocks a scenario can name (block 0 and block 1) */
#define SC_NPIN 96
#define SC_MAXLEN 65536
#define SC_MAXCORE 15
#define SC_KW_CHIP_RESET "chip-reset"   /* action keyword (H90) */

typedef enum { SA_KNOB_CLICK = 1, SA_KNOB_COUNTS, SA_KNOB_STEP, SA_CROWN_DOWN, SA_CROWN_UP, SA_CROWN_PRESS, SA_CROWN_LONG, SA_CROWN_HOLD, SA_WAIT,
               SA_CHIP_RESET, SA_CHIP_RESET_ZERO } ScActKind;   /* SA_CHIP_RESET: arg = the 32 bits to OR in (as int) */
/* arg: SA_KNOB_CLICK = +-1; SA_KNOB_COUNTS = signed count, 1..IC_KNOB_COUNTS_MAX; SA_KNOB_STEP = new step; SA_CROWN_HOLD and SA_WAIT = ms;
 * SA_CHIP_RESET = the bits (a 32-bit value stored as int); else 0 */
typedef struct { ScActKind kind; int arg; } ScAct;

typedef enum { ST_FRAME = 1, ST_FRAMES, ST_TIME, ST_ELAPSED, ST_GPIO, ST_BUS } ScTrigKind;
typedef enum { SG_HIGH = 1, SG_LOW, SG_RISE, SG_FALL } ScGpioMode;
typedef enum { SB_RD = 1, SB_WR, SB_RW } ScBusDir;
typedef enum { SS_WAIT = 0, SS_ARMED, SS_FIRED, SS_DONE } ScState;

typedef struct {
    char id[SC_IDLEN];
    int after;                      /* index of the step this one waits for, -1 = armed at the start */
    ScTrigKind tk;
    uint64_t n;                     /* frame: index; frames: count; time and elapsed: ns */
    unsigned pin;                   /* gpio */
    int block;
    bool gout;                      /* gpio: false = the line as driven INTO the chip, true = the line as driven BY the chip (the guest) */
    ScGpioMode gmode;
    ScBusDir bdir;                  /* bus */
    uint64_t addr, len, val, mask;
    bool has_val;
    int core;                       /* bus: -1 = any core */
    uint64_t count;                 /* gpio edge and bus: fire at the count-th match (default 1) */
    int64_t delay_ns;
    ScAct act[SC_MAXACTS];
    int nact;
    int line;                       /* source line */
    /* run state */
    ScState state;
    int64_t armed_ns;
    uint64_t armed_frame;
    uint64_t matched;
    int64_t fire_ns;
    bool late;                      /* a frame trigger that fired on a later frame than its number (armed after that frame had passed) */
    int next_act;
    int64_t next_due;               /* ns at which act[next_act] is due (wait actions are folded in) */
    int64_t done_ns;
    int fire_seq;                   /* order of firing, 1-based; 0 = not fired */
} ScStep;

/* what = 0: the step fired at now (late set for a late frame trigger); what = 1: the step finished at now */
typedef void (*ScNoteFn)(void *ctx, int what, const ScStep *st, int64_t now, bool late);

typedef struct {
    ScStep st[SC_MAXSTEPS];
    int n;
    bool has_cpd;
    int64_t cpd_milli;              /* counts per degree * 1000 */
    bool started;
    uint64_t frame_seen;
    int nfired;
    uint8_t gl[SC_NBLOCK][2][SC_NPIN];  /* last level per block, direction (0 in, 1 out) and pin: 0 unknown, 1 low, 2 high */
    ScNoteFn note;
    void *note_ctx;
} Scn;

/* ---- number parsing ---- */

/* A plain decimal ms value or count: 1..9 digits, no sign, no leading zero. Value must be within lo..hi. */
static inline int sc_range(const char *s, long lo, long hi, long *v)
{
    long x;

    if (ic_dec(s, &x) < 0 || x < lo || x > hi) { return -1; }
    *v = x;
    return 0;
}

/* An unsigned 64-bit number: 0x followed by 1..16 hex digits, or a plain decimal of up to 20 digits without a leading zero. */
static inline int sc_u64(const char *s, uint64_t *v)
{
    size_t n = strlen(s), i;
    uint64_t r = 0;

    if (n > 2 && s[0] == '0' && s[1] == 'x') {
        if (n - 2 > 16) { return -1; }
        for (i = 2; i < n; i++) {
            char c = s[i];
            int d;

            if (c >= '0' && c <= '9') { d = c - '0'; }
            else if (c >= 'a' && c <= 'f') { d = c - 'a' + 10; }
            else if (c >= 'A' && c <= 'F') { d = c - 'A' + 10; }
            else { return -1; }
            r = (r << 4) | (uint64_t)d;
        }
        *v = r;
        return 0;
    }
    if (n == 0 || n > 20 || (n > 1 && s[0] == '0')) { return -1; }
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') { return -1; }
        if (r > (UINT64_MAX - (uint64_t)(s[i] - '0')) / 10) { return -1; }
        r = r * 10 + (uint64_t)(s[i] - '0');
    }
    *v = r;
    return 0;
}

/* A decimal with at most 3 fraction digits, as thousandths: [sign] 1..maxint digits [. 1..3 digits]. No leading zero in the integer part unless
 * it is a lone 0. The sign is accepted only when allow_sign is set. */
static inline int sc_fixed(const char *s, bool allow_sign, int maxint, int64_t *milli)
{
    bool neg = false;
    int64_t ip = 0, fp = 0;
    int ni = 0, nf = 0;

    if (*s == '+' || *s == '-') {
        if (!allow_sign) { return -1; }
        neg = *s == '-';
        s++;
    }
    if (s[0] == '0' && s[1] >= '0' && s[1] <= '9') { return -1; }
    while (*s >= '0' && *s <= '9') {
        if (ni >= maxint) { return -1; }
        ip = ip * 10 + (*s - '0');
        ni++;
        s++;
    }
    if (ni == 0) { return -1; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            if (nf >= 3) { return -1; }
            fp = fp * 10 + (*s - '0');
            nf++;
            s++;
        }
        if (nf == 0) { return -1; }
        while (nf++ < 3) { fp *= 10; }
    }
    if (*s) { return -1; }
    *milli = (neg ? -1 : 1) * (ip * 1000 + fp);
    return 0;
}

/* ---- parser ---- */

static inline bool sc_id_ok(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n >= SC_IDLEN) { return false; }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) { return false; }
    }
    return true;
}

static inline int sc_find(const Scn *sc, const char *id)
{
    for (int i = 0; i < sc->n; i++) {
        if (!strcmp(sc->st[i].id, id)) { return i; }
    }
    return -1;
}

/* Error text: "line <ln>: <what>" with the offending word (cut to 24 characters, printable only) when there is one. */
static inline int sc_err(char *err, size_t en, int ln, const char *what, const char *word)
{
    char w[28];
    size_t k = 0;

    if (word) {
        for (; word[k] && k < 24; k++) { w[k] = (word[k] >= 0x20 && word[k] < 0x7f) ? word[k] : '?'; }
    }
    w[k] = 0;
    if (word) { snprintf(err, en, "line %d: %s '%s'", ln, what, w); }
    else { snprintf(err, en, "line %d: %s", ln, what); }
    return -1;
}

/* One action (words w[0..n-1], no ';'). Returns 0 or -1 with err. */
static inline int sc_parse_action(const Scn *sc, char **w, int n, ScAct *a, int ln, char *err, size_t en)
{
    long v;
    char line[SC_MAXLINE + 1];
    IcCmd c;
    char ice[64];

    if (n == 0) { return sc_err(err, en, ln, "empty-action", NULL); }
    if (!strcmp(w[0], "wait")) {
        if (n != 2 || sc_range(w[1], 1, SC_MAXWAIT_MS, &v) < 0) { return sc_err(err, en, ln, "usage: wait <1..600000 ms>", NULL); }
        a->kind = SA_WAIT; a->arg = (int)v;
        return 0;
    }
    if (!strcmp(w[0], "counts")) {
        if (n != 2 || (w[1][0] != '+' && w[1][0] != '-') || sc_range(w[1] + 1, 1, IC_KNOB_COUNTS_MAX, &v) < 0) {
            return sc_err(err, en, ln, "usage: counts +<n> or -<n>, n in 1..16376", NULL);
        }
        a->kind = SA_KNOB_COUNTS; a->arg = w[1][0] == '-' ? -(int)v : (int)v;
        return 0;
    }
    if (!strcmp(w[0], "rotate")) {
        int64_t deg, cnt;

        if (!sc->has_cpd) { return sc_err(err, en, ln, "rotate needs 'set counts-per-degree' before the first step", NULL); }
        if (n != 2 || sc_fixed(w[1], true, 5, &deg) < 0) { return sc_err(err, en, ln, "usage: rotate <signed degrees, up to 3 decimals>", NULL); }
        /* round half away from zero: |deg| <= 99999.999 and cpd <= 100000.000 keep the product below 2^63 */
        cnt = (deg * sc->cpd_milli) / 1000000;
        {
            int64_t rem = (deg * sc->cpd_milli) % 1000000;
            if (rem >= 500000) { cnt++; } else if (rem <= -500000) { cnt--; }
        }
        if (cnt == 0) { return sc_err(err, en, ln, "rotate rounds to zero counts", NULL); }
        if (cnt > IC_KNOB_COUNTS_MAX || cnt < -IC_KNOB_COUNTS_MAX) { return sc_err(err, en, ln, "rotate is more than 16376 counts", NULL); }
        a->kind = SA_KNOB_COUNTS; a->arg = (int)cnt;
        return 0;
    }
    if (!strcmp(w[0], SC_KW_CHIP_RESET)) {
        uint64_t bits = 0;

        if (n == 2 && !strcmp(w[1], "zero")) {
            a->kind = SA_CHIP_RESET_ZERO; a->arg = 0;
            return 0;
        }
        if (n != 1 && (n != 3 || strcmp(w[1], "bits") || sc_u64(w[2], &bits) < 0 || bits > 0xffffffffu)) {
            return sc_err(err, en, ln, "usage: chip-reset, chip-reset bits <32-bit value> or chip-reset zero", NULL);
        }
        a->kind = SA_CHIP_RESET; a->arg = (int)(uint32_t)bits;
        return 0;
    }
    if (!strcmp(w[0], "crown") && n >= 2 && !strcmp(w[1], "hold")) {
        if (n != 3 || sc_range(w[2], 1, SC_MAXHOLD_MS, &v) < 0) { return sc_err(err, en, ln, "usage: crown hold <1..20000 ms>", NULL); }
        a->kind = SA_CROWN_HOLD; a->arg = (int)v;
        return 0;
    }
    if (!strcmp(w[0], "knob") || !strcmp(w[0], "crown")) {
        size_t k = 0;

        for (int i = 0; i < n; i++) {
            size_t l = strlen(w[i]);
            if (k + l + 2 > sizeof(line)) { return sc_err(err, en, ln, "action-too-long", NULL); }
            if (i) { line[k++] = ' '; }
            memcpy(line + k, w[i], l);
            k += l;
        }
        line[k] = 0;
        if (ic_parse(line, &c, ice, sizeof(ice)) < 0) { return sc_err(err, en, ln, ice, NULL); }
        switch (c.kind) {
        case IC_KNOB: a->kind = SA_KNOB_CLICK; a->arg = c.arg; return 0;
        case IC_KNOB_COUNTS: a->kind = SA_KNOB_COUNTS; a->arg = c.arg; return 0;
        case IC_KNOB_STEP: a->kind = SA_KNOB_STEP; a->arg = c.arg; return 0;
        case IC_CROWN_DOWN: a->kind = SA_CROWN_DOWN; a->arg = 0; return 0;
        case IC_CROWN_UP: a->kind = SA_CROWN_UP; a->arg = 0; return 0;
        case IC_CROWN_PRESS: a->kind = SA_CROWN_PRESS; a->arg = 0; return 0;
        case IC_CROWN_LONG: a->kind = SA_CROWN_LONG; a->arg = 0; return 0;
        default: break;
        }
    }
    return sc_err(err, en, ln, "unknown-action", w[0]);
}

/* A clause value that must exist: w[i+1]. */
#define SC_NEED(i, n, what) do { if ((i) + 1 >= (n)) { return sc_err(err, en, ln, what, NULL); } } while (0)

/* One step statement (w[0] == "step"). */
static inline int sc_parse_step(Scn *sc, char **w, int n, int ln, char *err, size_t en)
{
    ScStep *s;
    int i = 2;
    long v;
    unsigned seen = 0;
    enum { C_DELAY = 1, C_BLOCK = 2, C_COUNT = 4, C_LEN = 8, C_CORE = 16, C_VALUE = 32, C_MASK = 64 };

    if (sc->n >= SC_MAXSTEPS) { return sc_err(err, en, ln, "too-many-steps", NULL); }
    if (n < 2) { return sc_err(err, en, ln, "usage: step <id> [after <id>] when <trigger> ... do <action>", NULL); }
    s = &sc->st[sc->n];
    memset(s, 0, sizeof(*s));
    s->after = -1;
    s->core = -1;
    s->count = 1;
    s->mask = UINT64_MAX;
    s->line = ln;
    if (!sc_id_ok(w[1])) { return sc_err(err, en, ln, "bad-step-id (1..23 of a-z 0-9 _ -)", w[1]); }
    if (sc_find(sc, w[1]) >= 0) { return sc_err(err, en, ln, "duplicate-step-id", w[1]); }
    if (!strcmp(w[1], "do") || !strcmp(w[1], "when") || !strcmp(w[1], "after")) { return sc_err(err, en, ln, "bad-step-id (reserved word)", w[1]); }
    snprintf(s->id, sizeof(s->id), "%s", w[1]);
    if (i < n && !strcmp(w[i], "after")) {
        SC_NEED(i, n, "after needs a step id");
        s->after = sc_find(sc, w[i + 1]);
        if (s->after < 0) { return sc_err(err, en, ln, "after names a step that is not defined above", w[i + 1]); }
        i += 2;
    }
    if (i >= n || strcmp(w[i], "when")) { return sc_err(err, en, ln, "expected 'when'", i < n ? w[i] : NULL); }
    i++;
    if (i >= n) { return sc_err(err, en, ln, "when needs a trigger", NULL); }
    if (!strcmp(w[i], "frame") || !strcmp(w[i], "frames")) {
        s->tk = w[i][5] ? ST_FRAMES : ST_FRAME;
        SC_NEED(i, n, "frame needs a number");
        if (sc_range(w[i + 1], 1, 999999999L, &v) < 0) { return sc_err(err, en, ln, "bad-frame-number (1..999999999)", w[i + 1]); }
        s->n = (uint64_t)v;
        i += 2;
    } else if (!strcmp(w[i], "time") || !strcmp(w[i], "elapsed")) {
        s->tk = w[i][0] == 't' ? ST_TIME : ST_ELAPSED;
        SC_NEED(i, n, "time needs milliseconds");
        if (sc_range(w[i + 1], s->tk == ST_TIME ? 0 : 1, SC_MAXMS, &v) < 0) { return sc_err(err, en, ln, "bad-ms-value (0..86400000, elapsed 1..)", w[i + 1]); }
        s->n = (uint64_t)v * 1000000u;
        i += 2;
    } else if (!strcmp(w[i], "gpio")) {
        s->tk = ST_GPIO;
        if (i + 3 >= n) { return sc_err(err, en, ln, "usage: gpio <pin> <in|out> <high|low|rise|fall>", NULL); }
        if (sc_range(w[i + 1], 0, SC_NPIN - 1, &v) < 0) { return sc_err(err, en, ln, "bad-gpio-pin (0..95)", w[i + 1]); }
        s->pin = (unsigned)v;
        if (!strcmp(w[i + 2], "in")) { s->gout = false; }
        else if (!strcmp(w[i + 2], "out")) { s->gout = true; }
        else { return sc_err(err, en, ln, "gpio direction must be in or out", w[i + 2]); }
        if (!strcmp(w[i + 3], "high")) { s->gmode = SG_HIGH; }
        else if (!strcmp(w[i + 3], "low")) { s->gmode = SG_LOW; }
        else if (!strcmp(w[i + 3], "rise")) { s->gmode = SG_RISE; }
        else if (!strcmp(w[i + 3], "fall")) { s->gmode = SG_FALL; }
        else { return sc_err(err, en, ln, "gpio mode must be high, low, rise or fall", w[i + 3]); }
        i += 4;
    } else if (!strcmp(w[i], "bus")) {
        s->tk = ST_BUS;
        if (i + 2 >= n) { return sc_err(err, en, ln, "usage: bus <rd|wr|rw> <addr>", NULL); }
        if (!strcmp(w[i + 1], "rd")) { s->bdir = SB_RD; }
        else if (!strcmp(w[i + 1], "wr")) { s->bdir = SB_WR; }
        else if (!strcmp(w[i + 1], "rw")) { s->bdir = SB_RW; }
        else { return sc_err(err, en, ln, "bus direction must be rd, wr or rw", w[i + 1]); }
        if (sc_u64(w[i + 2], &s->addr) < 0) { return sc_err(err, en, ln, "bad-bus-address", w[i + 2]); }
        s->len = 1;
        i += 3;
    } else {
        return sc_err(err, en, ln, "unknown-trigger", w[i]);
    }
    /* clauses up to 'do' */
    while (i < n && strcmp(w[i], "do")) {
        unsigned bit;
        const char *k = w[i];

        if (!strcmp(k, "delay")) { bit = C_DELAY; }
        else if (!strcmp(k, "block") && s->tk == ST_GPIO) { bit = C_BLOCK; }
        else if (!strcmp(k, "count") && ((s->tk == ST_GPIO && (s->gmode == SG_RISE || s->gmode == SG_FALL)) || s->tk == ST_BUS)) { bit = C_COUNT; }
        else if (!strcmp(k, "len") && s->tk == ST_BUS) { bit = C_LEN; }
        else if (!strcmp(k, "core") && s->tk == ST_BUS) { bit = C_CORE; }
        else if (!strcmp(k, "value") && s->tk == ST_BUS) { bit = C_VALUE; }
        else if (!strcmp(k, "mask") && s->tk == ST_BUS) { bit = C_MASK; }
        else { return sc_err(err, en, ln, "unknown-clause", k); }
        if (seen & bit) { return sc_err(err, en, ln, "clause given twice", k); }
        seen |= bit;
        SC_NEED(i, n, "clause needs a value");
        switch (bit) {
        case C_DELAY:
            if (sc_range(w[i + 1], 0, SC_MAXMS, &v) < 0) { return sc_err(err, en, ln, "bad-delay (0..86400000 ms)", w[i + 1]); }
            s->delay_ns = (int64_t)v * 1000000;
            break;
        case C_BLOCK:
            if (sc_range(w[i + 1], 0, SC_NBLOCK - 1, &v) < 0) { return sc_err(err, en, ln, "bad-gpio-block (0..1)", w[i + 1]); }
            s->block = (int)v;
            break;
        case C_COUNT:
            if (sc_range(w[i + 1], 1, SC_MAXCOUNT, &v) < 0) { return sc_err(err, en, ln, "bad-count (1..1000000)", w[i + 1]); }
            s->count = (uint64_t)v;
            break;
        case C_LEN:
            if (sc_range(w[i + 1], 1, SC_MAXLEN, &v) < 0) { return sc_err(err, en, ln, "bad-len (1..65536)", w[i + 1]); }
            s->len = (uint64_t)v;
            break;
        case C_CORE:
            if (sc_range(w[i + 1], 0, SC_MAXCORE, &v) < 0) { return sc_err(err, en, ln, "bad-core (0..15)", w[i + 1]); }
            s->core = (int)v;
            break;
        case C_VALUE:
            if (sc_u64(w[i + 1], &s->val) < 0) { return sc_err(err, en, ln, "bad-value", w[i + 1]); }
            s->has_val = true;
            break;
        default: /* C_MASK */
            if (sc_u64(w[i + 1], &s->mask) < 0) { return sc_err(err, en, ln, "bad-mask", w[i + 1]); }
            break;
        }
        i += 2;
    }
    if (s->tk == ST_BUS) {
        if ((seen & C_MASK) && !(seen & C_VALUE)) { return sc_err(err, en, ln, "mask needs value", NULL); }
        if (s->addr + (s->len - 1) < s->addr) { return sc_err(err, en, ln, "bus window wraps past the end of the address space", NULL); }
    }
    if (i >= n) { return sc_err(err, en, ln, "expected 'do'", NULL); }
    i++;
    /* actions, separated by ';' words */
    while (i < n || s->nact == 0) {
        int j = i, na;
        ScAct a;

        while (j < n && strcmp(w[j], ";")) { j++; }
        na = j - i;
        if (s->nact >= SC_MAXACTS) { return sc_err(err, en, ln, "too-many-actions (16)", NULL); }
        if (sc_parse_action(sc, w + i, na, &a, ln, err, en) < 0) { return -1; }
        s->act[s->nact++] = a;
        if (j >= n) { break; }
        i = j + 1;
        if (i >= n) { return sc_err(err, en, ln, "empty-action after the last ';'", NULL); }
    }
    s->state = SS_WAIT;
    sc->n++;
    return 0;
}

/* Parse a whole scenario file. 0 = ok; -1 = refused, err = "line <n>: <reason>" (line 0 = the file as a whole). The result is not usable after an error. */
static inline int sc_parse(Scn *sc, const char *text, size_t len, char *err, size_t en)
{
    size_t p = 0;
    int ln = 0;
    bool header = false;

    memset(sc, 0, sizeof(*sc));
    if (len > SC_MAXTEXT) { return sc_err(err, en, 0, "file is longer than 65536 bytes", NULL); }
    if (memchr(text, 0, len)) { return sc_err(err, en, 0, "file contains a NUL byte", NULL); }
    while (p < len) {
        char buf[SC_MAXLINE + 2];
        char *w[SC_MAXWORDS + 1];
        size_t k = 0;
        int n = 0;
        char *q;
        bool inword = false;

        ln++;
        while (p < len && text[p] != '\n') {
            if (k >= SC_MAXLINE) { return sc_err(err, en, ln, "line-too-long (511)", NULL); }
            buf[k++] = text[p++];
        }
        p++;                                         /* the newline */
        buf[k] = 0;
        q = strchr(buf, '#');
        if (q) { *q = 0; }
        for (q = buf; *q; q++) {
            unsigned char c = (unsigned char)*q;
            if (c == ' ' || c == '\t' || c == '\r') { *q = 0; inword = false; continue; }
            if (c < 0x21 || c > 0x7e) { return sc_err(err, en, ln, "non-printable or non-ASCII character", NULL); }
            if (!inword) {
                if (n >= SC_MAXWORDS) { return sc_err(err, en, ln, "too-many-words", NULL); }
                w[n++] = q;
                inword = true;
            }
        }
        if (n == 0) { continue; }
        if (!header) {
            if (n != 2 || strcmp(w[0], "ours-scenario") || strcmp(w[1], "v1")) { return sc_err(err, en, ln, "the first statement must be 'ours-scenario v1'", NULL); }
            header = true;
            continue;
        }
        if (!strcmp(w[0], "set")) {
            if (n != 3 || strcmp(w[1], "counts-per-degree")) { return sc_err(err, en, ln, "usage: set counts-per-degree <decimal>", NULL); }
            if (sc->has_cpd) { return sc_err(err, en, ln, "counts-per-degree is set twice", NULL); }
            if (sc->n > 0) { return sc_err(err, en, ln, "set must come before the first step", NULL); }
            if (sc_fixed(w[2], false, 6, &sc->cpd_milli) < 0 || sc->cpd_milli < 1 || sc->cpd_milli > 100000000) {
                return sc_err(err, en, ln, "bad counts-per-degree (0.001 .. 100000, up to 3 decimals)", w[2]);
            }
            sc->has_cpd = true;
            continue;
        }
        if (!strcmp(w[0], "step")) {
            if (sc_parse_step(sc, w, n, ln, err, en) < 0) { return -1; }
            continue;
        }
        return sc_err(err, en, ln, "unknown-statement", w[0]);
    }
    if (!header) { return sc_err(err, en, 0, "empty file: the first statement must be 'ours-scenario v1'", NULL); }
    if (sc->n == 0) { return sc_err(err, en, 0, "no steps", NULL); }
    return 0;
}

/* ---- engine ---- */

static inline void sc_skip_waits(ScStep *s)
{
    while (s->next_act < s->nact && s->act[s->next_act].kind == SA_WAIT) {
        s->next_due += (int64_t)s->act[s->next_act].arg * 1000000;
        s->next_act++;
    }
}

static inline void sc_fire(Scn *sc, ScStep *s, int64_t at, bool late);

static inline void sc_gpio_check_level(Scn *sc, ScStep *s, int64_t now)
{
    int lv = sc->gl[s->block][s->gout][s->pin];

    if ((s->gmode == SG_HIGH && lv == 2) || (s->gmode == SG_LOW && lv == 1)) { sc_fire(sc, s, now, false); }
}

static inline void sc_arm(Scn *sc, ScStep *s, int64_t at)
{
    s->state = SS_ARMED;
    s->armed_ns = at;
    s->armed_frame = sc->frame_seen;
    s->matched = 0;
    if (s->tk == ST_GPIO && (s->gmode == SG_HIGH || s->gmode == SG_LOW)) { sc_gpio_check_level(sc, s, at); }
}

static inline void sc_fire(Scn *sc, ScStep *s, int64_t at, bool late)
{
    s->state = SS_FIRED;
    s->fire_ns = at;
    s->late = late;
    s->fire_seq = ++sc->nfired;
    s->next_act = 0;
    s->next_due = at + s->delay_ns;
    sc_skip_waits(s);
    if (sc->note) { sc->note(sc->note_ctx, 0, s, at, late); }
}

/* Start the scenario at virtual time now: the steps without `after` are armed; the GPIO "out" lines start high (see docs/scenarios.md). */
static inline void sc_start(Scn *sc, int64_t now)
{
    sc->started = true;
    sc->frame_seen = 0;
    for (int b = 0; b < SC_NBLOCK; b++) { memset(sc->gl[b][1], 2, SC_NPIN); memset(sc->gl[b][0], 0, SC_NPIN); }
    for (int i = 0; i < sc->n; i++) {
        if (sc->st[i].after < 0) { sc_arm(sc, &sc->st[i], now); }
    }
}

/* Steps whose actions are all handed out and whose last wait is over finish; the steps that wait for them are armed at that nominal time. */
static inline void sc_complete_due(Scn *sc, int64_t now)
{
    bool again = true;

    while (again) {
        again = false;
        for (int i = 0; i < sc->n; i++) {
            ScStep *s = &sc->st[i];

            if (s->state == SS_FIRED && s->next_act >= s->nact && s->next_due <= now) {
                s->state = SS_DONE;
                s->done_ns = s->next_due;
                if (sc->note) { sc->note(sc->note_ctx, 1, s, s->done_ns, false); }
                for (int j = 0; j < sc->n; j++) {
                    if (sc->st[j].state == SS_WAIT && sc->st[j].after == i) { sc_arm(sc, &sc->st[j], s->done_ns); again = true; }
                }
            }
        }
    }
}

static inline void sc_time_triggers(Scn *sc, int64_t now)
{
    for (;;) {
        bool fired = false;

        sc_complete_due(sc, now);       /* may arm steps: they are looked at in the same pass */
        for (int i = 0; i < sc->n; i++) {
            ScStep *s = &sc->st[i];

            if (s->state != SS_ARMED) { continue; }
            if (s->tk == ST_TIME && now >= (int64_t)s->n) { sc_fire(sc, s, (int64_t)s->n, s->armed_ns > (int64_t)s->n); fired = true; }
            else if (s->tk == ST_ELAPSED && now >= s->armed_ns + (int64_t)s->n) { sc_fire(sc, s, s->armed_ns + (int64_t)s->n, false); fired = true; }
        }
        if (!fired) { break; }
    }
}

/* Event: LCDC frame number idx started at virtual time now. */
static inline void sc_ev_frame(Scn *sc, int64_t now, uint64_t idx)
{
    if (!sc->started) { return; }
    sc_complete_due(sc, now);
    sc->frame_seen = idx;
    for (int i = 0; i < sc->n; i++) {
        ScStep *s = &sc->st[i];

        if (s->state != SS_ARMED) { continue; }
        if (s->tk == ST_FRAME && idx >= s->n) { sc_fire(sc, s, now, idx > s->n); }
        else if (s->tk == ST_FRAMES && idx >= s->armed_frame + s->n) { sc_fire(sc, s, now, false); }
    }
}

/* Event: GPIO line (block, pin, direction out = driven by the chip) is now at level at virtual time now. A call that repeats the known level is
 * not an edge; the first call for a line only records it. */
static inline void sc_ev_gpio(Scn *sc, int64_t now, int block, unsigned pin, bool out, bool level)
{
    uint8_t prev, cur = level ? 2 : 1;

    if (!sc->started || block < 0 || block >= SC_NBLOCK || pin >= SC_NPIN) { return; }
    sc_complete_due(sc, now);
    prev = sc->gl[block][out][pin];
    sc->gl[block][out][pin] = cur;
    for (int i = 0; i < sc->n; i++) {
        ScStep *s = &sc->st[i];

        if (s->state != SS_ARMED || s->tk != ST_GPIO || s->block != block || s->pin != pin || s->gout != out) { continue; }
        if (s->gmode == SG_HIGH || s->gmode == SG_LOW) {
            sc_gpio_check_level(sc, s, now);
        } else if (prev != 0 && prev != cur && ((s->gmode == SG_RISE) == level)) {
            if (++s->matched >= s->count) { sc_fire(sc, s, now, false); }
        }
    }
}

/* The last level the engine saw for a line: 0 unknown, 1 low, 2 high (the machine glue uses it to report only changes). */
static inline int sc_gpio_level(const Scn *sc, int block, unsigned pin, bool out)
{
    if (block < 0 || block >= SC_NBLOCK || pin >= SC_NPIN) { return 0; }
    return sc->gl[block][out][pin];
}

/* Event: a CPU bus access of size bytes (1..8) at address addr; write = store; val = the value as the guest sees it (little-endian guest);
 * core = the CPU index. */
static inline void sc_ev_bus(Scn *sc, int64_t now, int core, uint64_t addr, unsigned size, bool write, uint64_t val)
{
    if (!sc->started || size == 0) { return; }
    sc_complete_due(sc, now);
    for (int i = 0; i < sc->n; i++) {
        ScStep *s = &sc->st[i];
        uint64_t last = addr + (size - 1), slast = s->addr + (s->len - 1), m;

        if (s->state != SS_ARMED || s->tk != ST_BUS) { continue; }
        if (s->bdir != SB_RW && (s->bdir == SB_WR) != write) { continue; }
        if (s->core >= 0 && s->core != core) { continue; }
        if (last < addr || last < s->addr || addr > slast) { continue; }
        if (s->has_val) {
            if (addr != s->addr || size > 8) { continue; }
            m = s->mask & (size == 8 ? UINT64_MAX : (((uint64_t)1 << (size * 8)) - 1));
            if ((val & m) != (s->val & m)) { continue; }
        }
        if (++s->matched >= s->count) { sc_fire(sc, s, now, false); }
    }
}

/* Hand out the actions that are due at virtual time now, in the order (due time, step number, action number), by calling emit for each. emit returns
 * false when it cannot take the action now (its queue is full): the action stays and the next poll offers it again (later actions are not offered
 * first). Returns the number of actions handed out. */
typedef bool (*ScEmitFn)(void *ctx, const ScStep *st, int idx, const ScAct *a, int64_t due);

static inline int sc_poll(Scn *sc, int64_t now, ScEmitFn emit, void *ctx)
{
    int emitted = 0;

    if (!sc->started) { return 0; }
    for (;;) {
        int best = -1;

        sc_time_triggers(sc, now);
        sc_complete_due(sc, now);
        for (int i = 0; i < sc->n; i++) {
            const ScStep *s = &sc->st[i];

            if (s->state == SS_FIRED && s->next_act < s->nact && s->next_due <= now && (best < 0 || s->next_due < sc->st[best].next_due)) { best = i; }
        }
        if (best < 0) { break; }
        {
            ScStep *s = &sc->st[best];

            if (!emit(ctx, s, s->next_act, &s->act[s->next_act], s->next_due)) { break; }
            emitted++;
            s->next_act++;
            sc_skip_waits(s);
        }
    }
    return emitted;
}

/* Trigger text for the press log and the notes (what the step waited for). */
static inline int sc_trigger_text(const ScStep *s, char *out, size_t n)
{
    switch (s->tk) {
    case ST_FRAME: return snprintf(out, n, "frame %llu", (unsigned long long)s->n);
    case ST_FRAMES: return snprintf(out, n, "frames %llu", (unsigned long long)s->n);
    case ST_TIME: return snprintf(out, n, "time %llu ms", (unsigned long long)(s->n / 1000000u));
    case ST_ELAPSED: return snprintf(out, n, "elapsed %llu ms", (unsigned long long)(s->n / 1000000u));
    case ST_GPIO: return snprintf(out, n, "gpio %u %s %s block %d", s->pin, s->gout ? "out" : "in",
                                  s->gmode == SG_HIGH ? "high" : s->gmode == SG_LOW ? "low" : s->gmode == SG_RISE ? "rise" : "fall", s->block);
    case ST_BUS: return snprintf(out, n, "bus %s 0x%llx len %llu", s->bdir == SB_RD ? "rd" : s->bdir == SB_WR ? "wr" : "rw",
                                 (unsigned long long)s->addr, (unsigned long long)s->len);
    }
    return snprintf(out, n, "?");
}

#endif
