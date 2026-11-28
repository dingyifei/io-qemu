/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of hw/arm/ours_scn_core.h (libc only): the scenario file parser (with mutation cases) and the trigger engine driven by synthetic events.
 * No guest, no QEMU. Synthetic addresses only. Build and run: tests/ours/run-scn-test.sh [path of docs/scenarios.md] */
#include <stdlib.h>
#include "ours_scn_core.h"

static int fails, checks;

#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define MS(x) ((int64_t)(x) * 1000000)

static Scn S;

static int parse(const char *t, char *err)
{
    return sc_parse(&S, t, strlen(t), err, SC_ERRLEN);
}

/* ---- the collected output of a run ---- */
typedef struct { int step, idx; ScActKind kind; int arg; int64_t due; } Out;
typedef struct { Out o[256]; int n; int refuse; int notes[64][2]; int64_t note_ns[64]; bool note_late[64]; int nn; uint64_t h; } Run;

static void fnv(Run *r, int64_t v) { r->h = (r->h ^ (uint64_t)v) * 1099511628211ull; }

static bool emit_cb(void *ctx, const ScStep *st, int idx, const ScAct *a, int64_t due)
{
    Run *r = ctx;
    Out *o;

    if (r->refuse > 0) { r->refuse--; return false; }
    o = &r->o[r->n++];
    o->step = (int)(st - S.st); o->idx = idx; o->kind = a->kind; o->arg = a->arg; o->due = due;
    fnv(r, o->step); fnv(r, idx); fnv(r, a->kind); fnv(r, a->arg); fnv(r, due);
    return true;
}

static void note_cb(void *ctx, int what, const ScStep *st, int64_t now, bool late)
{
    Run *r = ctx;

    if (r->nn < 64) {
        r->notes[r->nn][0] = what; r->notes[r->nn][1] = (int)(st - S.st); r->note_ns[r->nn] = now; r->note_late[r->nn] = late; r->nn++;
    }
    fnv(r, 1000 + what); fnv(r, (int)(st - S.st)); fnv(r, now);
}

static void begin(Run *r, const char *text, int64_t t0)
{
    char err[SC_ERRLEN];

    memset(r, 0, sizeof(*r));
    r->h = 1469598103934665603ull;
    if (parse(text, err) < 0) { printf("setup parse failed: %s\n", err); fails++; exit(1); }
    S.note = note_cb;
    S.note_ctx = r;
    sc_start(&S, t0);
}

static int poll(Run *r, int64_t now) { return sc_poll(&S, now, emit_cb, r); }

#define HDR "ours-scenario v1\n"

/* ---- engine tests ---- */

static void test_frame_and_delay(void)
{
    Run r;

    begin(&r, HDR "step a when frame 3 delay 250 do knob +1\n", 0);
    CHECK(poll(&r, MS(5)) == 0);
    sc_ev_frame(&S, MS(10), 1);
    sc_ev_frame(&S, MS(20), 2);
    CHECK(poll(&r, MS(25)) == 0 && S.st[0].state == SS_ARMED);
    sc_ev_frame(&S, MS(30), 3);
    CHECK(S.st[0].state == SS_FIRED && S.st[0].fire_ns == MS(30) && !S.st[0].late);
    CHECK(poll(&r, MS(100)) == 0);                         /* the delay is not over */
    CHECK(poll(&r, MS(280)) == 1 && r.o[0].due == MS(280) && r.o[0].kind == SA_KNOB_CLICK && r.o[0].arg == 1);
    CHECK(S.st[0].state == SS_DONE && S.st[0].done_ns == MS(280));
    sc_ev_frame(&S, MS(40), 4);                            /* a step fires once */
    CHECK(poll(&r, MS(300)) == 0 && S.nfired == 1);
}

static void test_wait_timeline_and_chain(void)
{
    Run r;

    begin(&r, HDR
          "step a when frame 1 do knob +1 ; wait 500 ; crown press ; wait 100 ; knob -1 ; wait 50\n"
          "step b after a when frames 2 do crown long\n"
          "step c after b when elapsed 100 do counts +1\n", 0);
    sc_ev_frame(&S, MS(10), 1);
    CHECK(poll(&r, MS(10)) == 1 && r.o[0].due == MS(10));
    CHECK(poll(&r, MS(509)) == 0);
    CHECK(poll(&r, MS(510)) == 1 && r.o[1].kind == SA_CROWN_PRESS && r.o[1].due == MS(510));
    CHECK(poll(&r, MS(615)) == 1 && r.o[2].kind == SA_KNOB_CLICK && r.o[2].arg == -1 && r.o[2].due == MS(610));
    CHECK(S.st[0].state == SS_FIRED);                      /* the trailing wait of 50 ms is not over */
    sc_ev_frame(&S, MS(640), 2);                           /* b is not armed yet: this frame does not count for it */
    CHECK(S.st[1].state == SS_WAIT);
    CHECK(poll(&r, MS(661)) == 0 && S.st[0].state == SS_DONE && S.st[0].done_ns == MS(660) && S.st[1].state == SS_ARMED && S.st[1].armed_frame == 2);
    sc_ev_frame(&S, MS(700), 3);
    CHECK(S.st[1].state == SS_ARMED);
    sc_ev_frame(&S, MS(710), 4);
    CHECK(S.st[1].state == SS_FIRED && S.st[1].fire_ns == MS(710));
    CHECK(poll(&r, MS(711)) == 1 && r.o[3].kind == SA_CROWN_LONG && r.o[3].due == MS(710));
    CHECK(S.st[2].state == SS_ARMED && S.st[2].armed_ns == MS(710));
    CHECK(poll(&r, MS(800)) == 0);
    CHECK(poll(&r, MS(811)) == 1 && r.o[4].kind == SA_KNOB_COUNTS && r.o[4].arg == 1 && r.o[4].due == MS(810));
}

static void test_time_triggers(void)
{
    Run r;

    begin(&r, HDR
          "step a when time 1000 do knob +2\n"
          "step b after a when elapsed 300 delay 20 do knob -2\n"
          "step c when time 0 do crown up\n", MS(0));
    CHECK(poll(&r, MS(0)) == 1 && r.o[0].step == 2);        /* time 0 fires at the first poll */
    CHECK(poll(&r, MS(999)) == 0);
    CHECK(poll(&r, MS(1500)) == 2 && r.o[1].step == 0 && r.o[1].due == MS(1000));   /* nominal time, not the poll time */
    CHECK(S.st[1].state == SS_DONE && S.st[1].fire_ns == MS(1300));                  /* a late poll still keeps the nominal chain times */
    CHECK(r.o[2].step == 1 && r.o[2].due == MS(1320));
}

static void test_wait_only_step_and_ordering(void)
{
    Run r;

    begin(&r, HDR
          "step a when time 10 do wait 40\n"
          "step b after a when elapsed 1 do knob +1\n"
          "step x when time 100 do knob +1\n"
          "step y when time 100 do knob -1\n", 0);
    CHECK(poll(&r, MS(1000)) == 3);
    CHECK(r.o[0].step == 1 && r.o[0].due == MS(51));        /* a: 10..50, b armed at 50, fires at 51 */
    CHECK(r.o[1].step == 2 && r.o[2].step == 3);            /* equal due: by step number */
}

static void test_gpio(void)
{
    Run r;

    begin(&r, HDR
          "step a when gpio 5 out fall do knob +1\n"
          "step b when gpio 7 in rise count 2 do knob +1\n"
          "step c when gpio 9 in high do knob +1\n"
          "step d when gpio 5 in low block 1 do knob +1\n", 0);
    CHECK(sc_gpio_level(&S, 0, 5, true) == 2 && sc_gpio_level(&S, 0, 5, false) == 0);   /* out lines start high, in lines unknown */
    sc_ev_gpio(&S, MS(1), 0, 5, true, true);                /* repeat of the known level: no edge */
    CHECK(S.st[0].state == SS_ARMED);
    sc_ev_gpio(&S, MS(2), 0, 5, false, false);              /* the "in" line of the same pin: first call records only */
    CHECK(S.st[0].state == SS_ARMED && sc_gpio_level(&S, 0, 5, false) == 1);
    sc_ev_gpio(&S, MS(3), 0, 5, true, false);
    CHECK(S.st[0].state == SS_FIRED && S.st[0].fire_ns == MS(3));
    sc_ev_gpio(&S, MS(4), 0, 7, false, false);              /* first call: not an edge */
    sc_ev_gpio(&S, MS(5), 0, 7, false, true);               /* rise 1 */
    CHECK(S.st[1].state == SS_ARMED && S.st[1].matched == 1);
    sc_ev_gpio(&S, MS(6), 0, 7, false, true);               /* repeat */
    sc_ev_gpio(&S, MS(7), 0, 7, false, false);
    sc_ev_gpio(&S, MS(8), 0, 7, false, true);               /* rise 2 */
    CHECK(S.st[1].state == SS_FIRED && S.st[1].fire_ns == MS(8));
    sc_ev_gpio(&S, MS(9), 0, 9, false, false);
    CHECK(S.st[2].state == SS_ARMED);
    sc_ev_gpio(&S, MS(10), 0, 9, false, true);              /* level: high seen */
    CHECK(S.st[2].state == SS_FIRED);
    sc_ev_gpio(&S, MS(11), 1, 5, false, false);             /* block 1 */
    CHECK(S.st[3].state == SS_FIRED);
    sc_ev_gpio(&S, MS(12), 2, 5, false, false);             /* a block that does not exist: ignored */
    sc_ev_gpio(&S, MS(12), 0, 200, false, false);           /* a pin that does not exist: ignored */
    CHECK(poll(&r, MS(20)) == 4);
}

static void test_gpio_level_at_arming(void)
{
    Run r;

    begin(&r, HDR
          "step a when time 10 do wait 5\n"
          "step b after a when gpio 3 out high do knob +1\n"
          "step c after a when gpio 4 in low do knob -1\n", 0);
    sc_ev_gpio(&S, MS(1), 0, 4, false, false);              /* known low before the step is armed */
    CHECK(poll(&r, MS(100)) == 2 && r.o[0].step == 1 && r.o[0].due == MS(15));   /* out lines start high: b fires when armed */
    CHECK(r.o[1].step == 2 && r.o[1].due == MS(15));        /* c: the in line was known low at arming */
}

static void test_bus(void)
{
    Run r;

    begin(&r, HDR
          "step a when bus rd 0x1000 len 8 do knob +1\n"
          "step b when bus wr 0x2000 value 0x5a mask 0xff do knob +1\n"
          "step c when bus rw 0x3000 len 4 count 3 core 1 do knob +1\n"
          "step d when bus wr 0xfffffffffffffff0 len 16 do knob +1\n", 0);
    sc_ev_bus(&S, MS(1), 0, 0x0ffc, 4, false, 0);           /* ends just below the window */
    sc_ev_bus(&S, MS(1), 0, 0x1008, 4, false, 0);           /* starts just above */
    sc_ev_bus(&S, MS(1), 0, 0x1000, 4, true, 0);            /* a write, step a wants reads */
    CHECK(S.st[0].state == SS_ARMED);
    sc_ev_bus(&S, MS(2), 0, 0x0ffe, 4, false, 0);           /* overlaps the first bytes */
    CHECK(S.st[0].state == SS_FIRED && S.st[0].fire_ns == MS(2));
    sc_ev_bus(&S, MS(3), 0, 0x2000, 4, true, 0x5b);
    sc_ev_bus(&S, MS(3), 0, 0x2001, 1, true, 0x5a);         /* value filter needs the access to start at the address */
    sc_ev_bus(&S, MS(3), 0, 0x2000, 4, false, 0x5a);        /* a read */
    CHECK(S.st[1].state == SS_ARMED);
    sc_ev_bus(&S, MS(4), 0, 0x2000, 4, true, 0x1234565a);   /* the mask keeps the low byte only */
    CHECK(S.st[1].state == SS_FIRED);
    sc_ev_bus(&S, MS(5), 0, 0x3000, 4, false, 0);           /* core 0: not this one */
    sc_ev_bus(&S, MS(5), 1, 0x3000, 4, false, 0);
    sc_ev_bus(&S, MS(6), 1, 0x3002, 2, true, 0);
    CHECK(S.st[2].state == SS_ARMED && S.st[2].matched == 2);
    sc_ev_bus(&S, MS(7), 1, 0x2fff, 2, false, 0);
    CHECK(S.st[2].state == SS_FIRED && S.st[2].fire_ns == MS(7));
    sc_ev_bus(&S, MS(8), 0, 0xfffffffffffffff8, 8, true, 0);   /* the top of the address space: no wrap */
    CHECK(S.st[3].state == SS_FIRED);
    CHECK(poll(&r, MS(10)) == 4);
}

static void test_late_frame_and_backpressure(void)
{
    Run r;

    begin(&r, HDR
          "step a when time 5 do wait 10\n"
          "step b after a when frame 2 do knob +1 ; knob -1\n", 0);
    sc_ev_frame(&S, MS(1), 1);
    sc_ev_frame(&S, MS(2), 2);
    sc_ev_frame(&S, MS(3), 3);
    CHECK(poll(&r, MS(20)) == 0 && S.st[1].state == SS_ARMED);
    sc_ev_frame(&S, MS(30), 4);
    {
        bool lateflag = false;
        for (int i = 0; i < r.nn; i++) { if (r.notes[i][0] == 0 && r.notes[i][1] == 1) { lateflag = r.note_late[i]; } }
        CHECK(S.st[1].state == SS_FIRED && S.st[1].late && lateflag);
    }   /* armed after frame 2 had passed: fires on the next frame, flagged late */
    r.refuse = 1;
    CHECK(poll(&r, MS(30)) == 0 && S.st[1].next_act == 0);  /* refused: stays */
    CHECK(poll(&r, MS(31)) == 2 && r.o[0].arg == 1 && r.o[1].arg == -1 && r.o[0].due == MS(30));
}

static void test_determinism_and_shift(void)
{
    const char *scn = HDR
        "set counts-per-degree 3.33\n"
        "step a when frame 4 do knob +1 ; wait 300 ; rotate 90\n"
        "step b after a when gpio 12 out fall delay 40 do crown hold 1200\n"
        "step c after b when bus wr 0x1234 do counts -7\n";
    uint64_t h[3];
    int64_t first_due[3][8], base[3] = { 0, 0, 5000 };

    for (int run = 0; run < 3; run++) {
        Run r;
        int64_t sh = MS(base[run]);

        begin(&r, scn, sh);
        for (unsigned f = 1; f <= 6; f++) { sc_ev_frame(&S, sh + MS(8 * f), f); poll(&r, sh + MS(8 * f)); }
        poll(&r, sh + MS(400));
        sc_ev_gpio(&S, sh + MS(401), 0, 12, true, false);
        poll(&r, sh + MS(500));
        poll(&r, sh + MS(1900));
        sc_ev_bus(&S, sh + MS(2000), 0, 0x1234, 4, true, 1);
        poll(&r, sh + MS(2000));
        CHECK(r.n == 4 && S.st[2].state == SS_DONE);
        for (int i = 0; i < r.n; i++) { first_due[run][i] = r.o[i].due - sh; }
        CHECK(r.o[1].kind == SA_KNOB_COUNTS && r.o[1].arg == 300);
        CHECK(r.o[2].kind == SA_CROWN_HOLD && r.o[2].arg == 1200);
        h[run] = r.h;
    }
    /* run 0 and run 1 are the same run: same digest. Run 2 starts 5 s later (the same guest, a delayed start): every due time relative to the start is
     * the same (WS2 acceptance b), the digest differs only because it holds absolute times. */
    CHECK(h[0] == h[1]);
    CHECK(h[2] != h[0]);
    for (int i = 0; i < 4; i++) { CHECK(first_due[0][i] == first_due[2][i]); }
}

/* ---- parser tests ---- */

static void bad(const char *text, const char *expect)
{
    char err[SC_ERRLEN] = "";
    int rc = parse(text, err);

    checks++;
    if (rc == 0 || !strstr(err, expect) || strncmp(err, "line ", 5)) {
        printf("FAIL parse case: wanted an error containing '%s', got rc=%d err='%s'\n  text: %.100s\n", expect, rc, err, text);
        fails++;
    }
}

static void good(const char *text)
{
    char err[SC_ERRLEN] = "";

    checks++;
    if (parse(text, err) != 0) { printf("FAIL parse case: wanted ok, got '%s'\n  text: %.100s\n", err, text); fails++; }
}

static void test_parse_cases(void)
{
    char err[SC_ERRLEN];

    good(HDR "step a when frame 1 do knob +1\n");
    good(HDR "# c\n\n  step a   when\tframe 1 do knob +1   # tail\r\nstep b after a when frames 9 do crown hold 20000\n");
    good(HDR "step a when frame 1 do crown release ; crown long-press\n");   /* the socket's synonyms */
    good(HDR "step a when gpio 95 in high do wait 600000\n");
    good(HDR "step a when bus rd 0xffffffffffffffff do counts +16376\n");
    good(HDR "step a when bus rd 18446744073709551615 do counts -16376\n");
    good(HDR "step a when time 0 delay 0 do knob step 2047\n");
    good(HDR "set counts-per-degree 0.001\nstep a when time 0 do rotate 99999.999\n");
    CHECK(S.st[0].act[0].arg == 100);                        /* 99999.999 deg * 0.001 = 99.99 -> 100 */
    good(HDR "set counts-per-degree 3.33\nstep a when time 0 do rotate -90 ; rotate 0.3 ; rotate 1\n");
    CHECK(S.st[0].act[0].arg == -300 && S.st[0].act[1].arg == 1 && S.st[0].act[2].arg == 3);   /* 299.7 -> 300, 0.999 -> 1, 3.33 -> 3 */
    CHECK(S.has_cpd && S.cpd_milli == 3330);
    good(HDR "set counts-per-degree 100000\nstep a when time 0 do rotate 0.16\n");
    CHECK(S.st[0].act[0].arg == 16000);

    bad("", "empty file");
    bad("# only a comment\n", "empty file");
    bad(HDR, "no steps");
    bad("step a when frame 1 do knob +1\n", "first statement");
    bad("ours-scenario v2\nstep a when frame 1 do knob +1\n", "first statement");
    bad("ours-scenario v1 x\nstep a when frame 1 do knob +1\n", "first statement");
    bad(HDR "frobnicate\n", "unknown-statement");
    bad(HDR "step\n", "usage: step");
    bad(HDR "step A when frame 1 do knob +1\n", "bad-step-id");
    bad(HDR "step aaaaaaaaaaaaaaaaaaaaaaaa when frame 1 do knob +1\n", "bad-step-id");    /* 24 characters */
    good(HDR "step aaaaaaaaaaaaaaaaaaaaaaa when frame 1 do knob +1\n");                    /* 23 characters */
    bad(HDR "step a when frame 1 do knob +1\nstep a when frame 2 do knob +1\n", "duplicate-step-id");
    bad(HDR "step do when frame 1 do knob +1\n", "reserved word");
    bad(HDR "step a after when when frame 1 do knob +1\n", "not defined above");
    bad(HDR "step a after b when frame 1 do knob +1\n", "not defined above");
    bad(HDR "step a after a when frame 1 do knob +1\n", "not defined above");
    bad(HDR "step a after\n", "after needs");
    bad(HDR "step a frame 1 do knob +1\n", "expected 'when'");
    bad(HDR "step a when\n", "needs a trigger");
    bad(HDR "step a when sometime do knob +1\n", "unknown-trigger");
    bad(HDR "step a when frame do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame 0 do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame 01 do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame -1 do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame 1000000000 do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame 1.5 do knob +1\n", "bad-frame-number");
    bad(HDR "step a when frame 1\n", "expected 'do'");
    bad(HDR "step a when frame 1 do\n", "empty-action");
    bad(HDR "step a when frame 1 do knob +1 ;\n", "empty-action after");
    bad(HDR "step a when frame 1 do ; knob +1\n", "empty-action");
    bad(HDR "step a when frame 1 do knob +1 ; ; knob +1\n", "empty-action");
    bad(HDR "step a when time 86400001 do knob +1\n", "bad-ms-value");
    bad(HDR "step a when elapsed 0 do knob +1\n", "bad-ms-value");
    bad(HDR "step a when time 5 delay 86400001 do knob +1\n", "bad-delay");
    bad(HDR "step a when time 5 delay 1 delay 2 do knob +1\n", "clause given twice");
    bad(HDR "step a when time 5 delay do knob +1\n", "bad-delay");
    bad(HDR "step a when time 5 len 4 do knob +1\n", "unknown-clause");
    bad(HDR "step a when gpio 96 in high do knob +1\n", "bad-gpio-pin");
    bad(HDR "step a when gpio 1 up high do knob +1\n", "direction must be");
    bad(HDR "step a when gpio 1 in sideways do knob +1\n", "mode must be");
    bad(HDR "step a when gpio 1 in high count 2 do knob +1\n", "unknown-clause");        /* count only for edges */
    bad(HDR "step a when gpio 1 in rise block 2 do knob +1\n", "bad-gpio-block");
    bad(HDR "step a when gpio 1 in rise count 0 do knob +1\n", "bad-count");
    bad(HDR "step a when gpio 1 in rise count 1000001 do knob +1\n", "bad-count");
    bad(HDR "step a when gpio 1 in\n", "usage: gpio");
    bad(HDR "step a when bus rd do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd\n", "usage: bus");
    bad(HDR "step a when bus xx 0x10 do knob +1\n", "bus direction");
    bad(HDR "step a when bus rd 0x do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd 0x10000000000000000 do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd 18446744073709551616 do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd 0x1g do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd 012 do knob +1\n", "bad-bus-address");
    bad(HDR "step a when bus rd 0x10 len 0 do knob +1\n", "bad-len");
    bad(HDR "step a when bus rd 0x10 len 65537 do knob +1\n", "bad-len");
    bad(HDR "step a when bus rd 0xffffffffffffffff len 2 do knob +1\n", "wraps");
    bad(HDR "step a when bus rd 0x10 core 16 do knob +1\n", "bad-core");
    bad(HDR "step a when bus rd 0x10 mask 0xff do knob +1\n", "mask needs value");
    bad(HDR "step a when bus rd 0x10 value zz do knob +1\n", "bad-value");
    bad(HDR "step a when bus rd 0x10 value 1 value 2 do knob +1\n", "clause given twice");
    bad(HDR "step a when bus rd 0x10 block 1 do knob +1\n", "unknown-clause");
    bad(HDR "step a when frame 1 do knob\n", "usage-knob");
    bad(HDR "step a when frame 1 do knob 5\n", "usage-knob");
    bad(HDR "step a when frame 1 do knob +16377\n", "knob-count-out-of-range");
    bad(HDR "step a when frame 1 do knob step 0\n", "knob-step-out-of-range");
    bad(HDR "step a when frame 1 do knob step 2048\n", "knob-step-out-of-range");
    bad(HDR "step a when frame 1 do crown\n", "usage-crown");
    bad(HDR "step a when frame 1 do crown tap\n", "usage-crown");
    bad(HDR "step a when frame 1 do crown hold\n", "usage: crown hold");
    bad(HDR "step a when frame 1 do crown hold 0\n", "usage: crown hold");
    bad(HDR "step a when frame 1 do crown hold 20001\n", "usage: crown hold");
    bad(HDR "step a when frame 1 do chip-reset 5\n", "usage: chip-reset");
    bad(HDR "step a when frame 1 do chip-reset bits\n", "usage: chip-reset");
    bad(HDR "step a when frame 1 do chip-reset bits 0x100000000\n", "usage: chip-reset");
    bad(HDR "step a when frame 1 do chip-reset bits -1\n", "usage: chip-reset");
    bad(HDR "step a when frame 1 do chip-reset zero 1\n", "usage: chip-reset");
    bad(HDR "step a when frame 1 do chip-reset bit 1\n", "usage: chip-reset");
    good(HDR "step a when frame 1 do chip-reset\n");
    CHECK(S.n == 1 && S.st[0].nact == 1 && S.st[0].act[0].kind == SA_CHIP_RESET && S.st[0].act[0].arg == 0);
    good(HDR "step a when frame 1 do chip-reset bits 0xfedc0000 ; wait 5 ; chip-reset zero\n");
    CHECK(S.n == 1 && S.st[0].nact == 3 && S.st[0].act[0].kind == SA_CHIP_RESET && (uint32_t)S.st[0].act[0].arg == 0xfedc0000u &&
          S.st[0].act[2].kind == SA_CHIP_RESET_ZERO);
    good(HDR "step a when frame 1 do chip-reset bits 4294967295\n");
    CHECK(S.n == 1 && (uint32_t)S.st[0].act[0].arg == 0xffffffffu);
    bad(HDR "step a when frame 1 do wait\n", "usage: wait");
    bad(HDR "step a when frame 1 do wait 0\n", "usage: wait");
    bad(HDR "step a when frame 1 do wait 600001\n", "usage: wait");
    bad(HDR "step a when frame 1 do counts 5\n", "usage: counts");
    bad(HDR "step a when frame 1 do counts +0\n", "usage: counts");
    bad(HDR "step a when frame 1 do counts +16377\n", "usage: counts");
    bad(HDR "step a when frame 1 do rotate 90\n", "rotate needs");
    bad(HDR "set counts-per-degree 3\nstep a when frame 1 do rotate\n", "usage: rotate");
    bad(HDR "set counts-per-degree 3\nstep a when frame 1 do rotate 1.2345\n", "usage: rotate");
    bad(HDR "set counts-per-degree 3\nstep a when frame 1 do rotate 100000\n", "usage: rotate");
    bad(HDR "set counts-per-degree 3\nstep a when frame 1 do rotate 0.1\n", "rounds to zero");
    bad(HDR "set counts-per-degree 100000\nstep a when frame 1 do rotate 1\n", "more than 16376");
    bad(HDR "set counts-per-degree 0\nstep a when frame 1 do knob +1\n", "bad counts-per-degree");
    bad(HDR "set counts-per-degree 1000000\nstep a when frame 1 do knob +1\n", "bad counts-per-degree");
    bad(HDR "set counts-per-degree -3\nstep a when frame 1 do knob +1\n", "bad counts-per-degree");
    bad(HDR "set counts-per-degree 3.3333\nstep a when frame 1 do knob +1\n", "bad counts-per-degree");
    bad(HDR "set counts-per-degree 3\nset counts-per-degree 4\nstep a when frame 1 do knob +1\n", "set twice");
    bad(HDR "step a when frame 1 do knob +1\nset counts-per-degree 3\n", "before the first step");
    bad(HDR "set colour red\n", "usage: set");
    bad(HDR "step a when frame 1 do knob +1\n\x01" "x\n", "non-printable");
    bad(HDR "step a when frame 1 do knob +1 \xc3\xa9\n", "non-printable");
    {
        char big[SC_MAXLINE + 64];

        memset(big, 'x', sizeof(big));
        memcpy(big, HDR "step a when frame 1 do knob +1 # ", 34);
        big[sizeof(big) - 1] = 0;
        bad(big, "line-too-long");
    }
    {   /* a NUL byte: only the length-aware entry sees it */
        const char t[] = HDR "step a when frame 1 do knob +1\0\n";

        checks++;
        if (sc_parse(&S, t, sizeof(t) - 1, err, sizeof(err)) == 0 || !strstr(err, "NUL")) { printf("FAIL NUL case: %s\n", err); fails++; }
    }
    {   /* 65 steps, 17 actions */
        static char t[SC_MAXTEXT];
        size_t k = 0;

        k += (size_t)snprintf(t + k, sizeof(t) - k, HDR);
        for (int i = 0; i < 65; i++) { k += (size_t)snprintf(t + k, sizeof(t) - k, "step s%d when frame 1 do knob +1\n", i); }
        bad(t, "too-many-steps");
        k = (size_t)snprintf(t, sizeof(t), HDR "step a when frame 1 do knob +1");
        for (int i = 0; i < 16; i++) { k += (size_t)snprintf(t + k, sizeof(t) - k, " ; knob +1"); }
        strcat(t, "\n");
        bad(t, "too-many-actions");
        t[strlen(t) - 11] = 0;                               /* 16 actions: fine */
        strcat(t, "\n");
        good(t);
        memset(t, ' ', sizeof(t));
        checks++;
        if (sc_parse(&S, t, SC_MAXTEXT + 1, err, sizeof(err)) == 0 || !strstr(err, "longer than")) { printf("FAIL oversized file\n"); fails++; }
    }
    /* the word limit: SC_MAXWORDS words on one line */
    {
        static char t[SC_MAXLINE + 64];
        size_t k = (size_t)snprintf(t, sizeof(t), HDR "step a when frame 1 do ");

        for (int i = 0; i < 250 && k < SC_MAXLINE - 2; i++) { t[k++] = 'x'; t[k++] = ' '; }
        t[k] = 0;
        bad(t, "too-many-words");
    }
}

/* ---- mutation tests over the documented example ---- */

static char gold[SC_MAXTEXT];

static void load_gold(const char *docs)
{
    FILE *f = docs ? fopen(docs, "r") : NULL;
    char line[600];
    bool in = false;
    size_t k = 0;

    if (!f) { printf("FAIL cannot open the docs file '%s'\n", docs ? docs : "(none)"); fails++; exit(1); }
    while (fgets(line, sizeof(line), f)) {
        if (!in && !strcmp(line, "```scenario\n")) { in = true; continue; }
        if (in && !strcmp(line, "```\n")) { break; }
        if (in) { k += (size_t)snprintf(gold + k, sizeof(gold) - k, "%s", line); }
    }
    fclose(f);
    CHECK(k > 200);
}

static void test_gold_and_mutants(void)
{
    char err[SC_ERRLEN];
    char m[SC_MAXTEXT];
    static const char *junk[] = { "", "x", "-5", "0x", "99999999999999999999", "+", ";", "do", "when", "0", "1.5" };
    int nwords = 0, accepted_del = 0, rejected_del = 0, accepted_rep = 0, rejected_rep = 0;
    size_t n = strlen(gold);

    CHECK(parse(gold, err) == 0);
    CHECK(S.n >= 6);
    if (fails) { printf("gold parse error: %s\n", err); }
    /* word-level mutants: for every word of every non-comment line, (a) delete it, (b) replace it by each junk word */
    for (size_t i = 0; i < n; ) {
        size_t j = i;
        while (j < n && gold[j] != ' ' && gold[j] != '\n' && gold[j] != '\t') { j++; }
        if (j > i) {
            /* skip words inside comments: find the line start and look for a '#' before i */
            size_t ls = i, hash = 0;
            while (ls > 0 && gold[ls - 1] != '\n') { ls--; }
            for (size_t q = ls; q < i; q++) { if (gold[q] == '#') { hash = 1; } }
            if (!hash && gold[i] != '#') {
                nwords++;
                memcpy(m, gold, i); memcpy(m + i, gold + j, n - j); m[n - (j - i)] = 0;
                if (sc_parse(&S, m, strlen(m), err, sizeof(err)) == 0) {
                    accepted_del++;
                    printf("note: deleting the word at offset %zu ('%.*s') is accepted\n", i, (int)(j - i), gold + i);
                } else { rejected_del++; CHECK(!strncmp(err, "line ", 5)); }
                for (size_t q = 0; q < sizeof(junk) / sizeof(junk[0]); q++) {
                    size_t jl = strlen(junk[q]);

                    memcpy(m, gold, i); memcpy(m + i, junk[q], jl); memcpy(m + i + jl, gold + j, n - j); m[n - (j - i) + jl] = 0;
                    if (sc_parse(&S, m, strlen(m), err, sizeof(err)) == 0) {
                        char ow[40];
                        bool is_id = i >= 5 && !memcmp(gold + i - 5, "step ", 5);
                        bool numeric = (gold[i] >= '0' && gold[i] <= '9') || gold[i] == '+' || gold[i] == '-';

                        snprintf(ow, sizeof(ow), "%.*s", (int)(j - i), gold + i);
                        accepted_rep++;
                        /* explained: the same word again, a step id (any id will do), or a number replaced by another valid number */
                        if (strcmp(ow, junk[q]) && !is_id && !numeric) {
                            printf("FAIL unexplained accepted mutant: '%s' at offset %zu replaced by '%s'\n", ow, i, junk[q]);
                            fails++;
                        }
                    } else { rejected_rep++; CHECK(!strncmp(err, "line ", 5)); }
                }
            }
        }
        i = j + 1;
    }
    printf("mutation: %d words; deletions %d refused, %d accepted; replacements %d refused, %d accepted\n", nwords, rejected_del, accepted_del, rejected_rep, accepted_rep);
    CHECK(nwords > 100);
    CHECK(accepted_del == 0);                                /* every word of the example matters */
    CHECK(rejected_del > 100 && rejected_rep > 500);
    /* byte-level mutants: deterministic pseudo-random flips, inserts and cuts: never a crash (ASan) and the error text is well formed */
    {
        uint64_t x = 88172645463325252ull;
        int ok = 0, refused = 0;

        for (int it = 0; it < 30000; it++) {
            size_t len = n;

            memcpy(m, gold, n);
            for (int k = 0; k < 1 + it % 4; k++) {
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                size_t pos = (size_t)(x % (len + 1));
                x ^= x << 13; x ^= x >> 7; x ^= x << 17;
                switch (x % 3) {
                case 0: if (pos < len) { m[pos] = (char)(x >> 8); } break;
                case 1: if (len + 1 < sizeof(m)) { memmove(m + pos + 1, m + pos, len - pos); m[pos] = (char)(x >> 8); len++; } break;
                default: if (pos < len) { memmove(m + pos, m + pos + 1, len - pos - 1); len--; } break;
                }
            }
            if (sc_parse(&S, m, len, err, sizeof(err)) == 0) { ok++; CHECK(S.n >= 1 && S.n <= SC_MAXSTEPS); }
            else { refused++; CHECK(!strncmp(err, "line ", 5) && strlen(err) < SC_ERRLEN); }
        }
        printf("byte mutants: %d accepted, %d refused\n", ok, refused);
    }
}

int main(int argc, char **argv)
{
    test_frame_and_delay();
    test_wait_timeline_and_chain();
    test_time_triggers();
    test_wait_only_step_and_ordering();
    test_gpio();
    test_gpio_level_at_arming();
    test_bus();
    test_late_frame_and_backpressure();
    test_determinism_and_shift();
    test_parse_cases();
    load_gold(argc > 1 ? argv[1] : NULL);
    test_gold_and_mutants();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
