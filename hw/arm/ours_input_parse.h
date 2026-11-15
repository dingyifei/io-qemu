/* Line protocol of the input socket: parser, line assembler and press-log line formatter, libc only.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why a header with no QEMU include: hw/arm/ours_input_sock.c and a host test can compile the very same code.
 *
 * Protocol (one command per line, "\n" or "\r\n", lowercase, single spaces between words, at most IC_MAXLINE bytes):
 *   hello                 version and the supported commands
 *   time                  current virtual time in ns
 *   knob +1 | knob -1     ONE CLICK: one OTS knob sample of +-<current knob step> counts. The step starts as OURS_INPUT_KNOB_STEP (default 400, the
 *                         value of the scripted runs) and is changed by `knob step <n>`. NOTE: "+1" and "-1" are clicks, NOT one count; to
 *                         send exactly one count use `knob step 1` and then `knob +1`. This is what old clients and old logs meant, so it is kept.
 *   knob step <n>         set the current knob step (counts per click) to n, 1..IC_KNOB_STEP_MAX; answer "ok step=<n>"; no queue, no wait for a round.
 *   knob +<n> | knob -<n> the counts form (n = 2..IC_KNOB_COUNTS_MAX, a plain decimal number): n counts as ONE gesture in one direction, independent of
 *                         the step. Up to IC_KNOB_SAMPLE_MAX (the 12-bit signed delta of the sensor) counts go into one sample; a larger n is split into
 *                         samples of at most that size (full samples first, the remainder last) that are all applied in the SAME round, in order.
 *   crown down | up       raw crown button edges (release is accepted as a synonym of up)
 *   crown press           down now, up after OURS_INPUT_TAP_MS (default 200 ms virtual, the tap of the scripted runs)
 *   crown long            down now, up after OURS_INPUT_LONG_MS (default 1800 ms virtual, the long press of the scripted runs)
 *   fold | unfold         NOT IMPLEMENTED (no fold/hall sensor model in the machine): answered "err not-implemented ..."
 *   quit                  close this connection (no effect on the guest)
 * Numbers are plain decimal digits: no sign inside the digits, no leading zero ("+01", "step 0400" are refused), at most 9 digits.
 * Reply: "ok ..." or "err <reason>", one line per command, in command order per client. The error replies are the IC_E_* strings below (the unit
 * test checks that every one of them is listed in the protocol note). A line with a NUL byte is rejected whole ("err bad-byte"). */
#ifndef OURS_INPUT_PARSE_H
#define OURS_INPUT_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IC_MAXLINE 255
#define IC_KNOB_SAMPLE_MAX 2047     /* the sensor's 12-bit signed delta: the largest |count| of one sample */
#define IC_KNOB_STEP_MAX 2047       /* `knob step <n>` and OURS_INPUT_KNOB_STEP: 1..this */
#define IC_KNOB_MAX_SAMPLES 8       /* samples one `knob +<n>` command may make: the sensor model queues only 16 samples (OTS_MAXQ) and drops the rest */
#define IC_KNOB_COUNTS_MAX (IC_KNOB_SAMPLE_MAX * IC_KNOB_MAX_SAMPLES)    /* 16376 counts */

/* Every error reply the server sends, verbatim (the reason is the first word after "err ", an optional note follows). The parse reasons that
 * ic_parse writes (empty-command, unknown-command, usage-knob-+1-or--1, usage-knob-step-1..2047, knob-step-out-of-range-1..2047,
 * knob-count-out-of-range-2..16376, usage-crown-down|up|press|long, too-many-words, line-too-long) are sent as "err <reason>" by the server.
 * The three knob reasons are separate; usage-knob-+1-or--1 is still what any other malformed knob line gets (an old binary answers it to `knob step 150`). */
#define IC_E_LINE_TOO_LONG "err line-too-long"
#define IC_E_BAD_BYTE "err bad-byte"
#define IC_E_NOT_RUNNING "err not-running"
#define IC_E_NO_KNOB "err no-knob-device (OURS_KNOB is not set)"
#define IC_E_NO_CROWN "err no-crown-device (no miband-gpio-button with pin=1)"
#define IC_E_BUSY "err busy queue-full"
#define IC_E_NOT_IMPL "err not-implemented no-fold-sensor-model-in-this-machine"
#define IC_E_TOO_MANY_CLIENTS "err too-many-clients"
#define IC_E_TOO_MANY_PIPELINED "err too-many-pipelined-commands"

typedef enum {
    IC_HELLO = 1, IC_TIME, IC_KNOB, IC_CROWN_DOWN, IC_CROWN_UP, IC_CROWN_PRESS, IC_CROWN_LONG, IC_FOLD, IC_UNFOLD, IC_QUIT,
    IC_KNOB_STEP, IC_KNOB_COUNTS    
} IcKind;

/* arg: IC_KNOB = direction +1 / -1 (one click of the current step); IC_KNOB_STEP = the new step n; IC_KNOB_COUNTS = the signed count (|arg| >= 2); else 0 */
typedef struct { IcKind kind; int arg; } IcCmd;

#define IC_COMMANDS "hello time knob crown quit"    /* what `hello` lists as supported (fold/unfold are answered but not implemented) */

/* A plain decimal number: 1 to 9 digits, no sign, no leading zero (a lone "0" is a number). Returns 0 and the value, or -1 for anything else. */
static inline int ic_dec(const char *s, long *v)
{
    size_t n = strlen(s);

    if (n == 0 || n > 9 || (n > 1 && s[0] == '0')) { return -1; }
    *v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') { return -1; }
        *v = *v * 10 + (s[i] - '0');
    }
    return 0;
}

/* The samples of a counts command (n > 0 counts): how many, and the size of sample i (0-based). Full samples of IC_KNOB_SAMPLE_MAX first, then the
 * remainder; the sizes add up to n. */
static inline int ic_knob_nsamples(int n)
{
    return (n + IC_KNOB_SAMPLE_MAX - 1) / IC_KNOB_SAMPLE_MAX;
}
static inline int ic_knob_sample(int n, int i)
{
    int rest = n - i * IC_KNOB_SAMPLE_MAX;

    return rest > IC_KNOB_SAMPLE_MAX ? IC_KNOB_SAMPLE_MAX : rest;
}

/* Parse one line (without the line end). Returns 0 and fills *c, or -1 and writes the error reason (no spaces except where shown) to err. */
static inline int ic_parse(const char *line, IcCmd *c, char *err, size_t errn)
{
    char w[4][IC_MAXLINE + 1];
    int n = 0;
    const char *p = line;

    c->kind = 0;
    c->arg = 0;
    while (*p) {
        size_t k = 0;
        if (*p == ' ') { p++; continue; }
        if (n == 4) { snprintf(err, errn, "too-many-words"); return -1; }
        while (*p && *p != ' ') {
            if (k >= IC_MAXLINE) { snprintf(err, errn, "line-too-long"); return -1; }
            w[n][k++] = *p++;
        }
        w[n][k] = 0;
        n++;
    }
    if (n == 0) { snprintf(err, errn, "empty-command"); return -1; }
    if (!strcmp(w[0], "hello") && n == 1) { c->kind = IC_HELLO; return 0; }
    if (!strcmp(w[0], "time") && n == 1) { c->kind = IC_TIME; return 0; }
    if (!strcmp(w[0], "quit") && n == 1) { c->kind = IC_QUIT; return 0; }
    if (!strcmp(w[0], "fold") && n == 1) { c->kind = IC_FOLD; return 0; }
    if (!strcmp(w[0], "unfold") && n == 1) { c->kind = IC_UNFOLD; return 0; }
    if (!strcmp(w[0], "knob")) {
        long v;

        if (n >= 2 && !strcmp(w[1], "step")) {      /* knob step <n> */
            if (n != 3 || ic_dec(w[2], &v) < 0) { snprintf(err, errn, "usage-knob-step-1..2047"); return -1; }
            if (v < 1 || v > IC_KNOB_STEP_MAX) { snprintf(err, errn, "knob-step-out-of-range-1..2047"); return -1; }
            c->kind = IC_KNOB_STEP; c->arg = (int)v;
            return 0;
        }
        if (n != 2) { snprintf(err, errn, "usage-knob-+1-or--1"); return -1; }
        if (!strcmp(w[1], "+1")) { c->kind = IC_KNOB; c->arg = 1; return 0; }      /* a click, not one count (see the top of this file) */
        if (!strcmp(w[1], "-1")) { c->kind = IC_KNOB; c->arg = -1; return 0; }
        if ((w[1][0] == '+' || w[1][0] == '-') && ic_dec(w[1] + 1, &v) == 0) {      /* knob +<n> | knob -<n> */
            if (v < 2 || v > IC_KNOB_COUNTS_MAX) { snprintf(err, errn, "knob-count-out-of-range-2..16376"); return -1; }
            c->kind = IC_KNOB_COUNTS; c->arg = w[1][0] == '-' ? -(int)v : (int)v;
            return 0;
        }
        snprintf(err, errn, "usage-knob-+1-or--1");
        return -1;
    }
    if (!strcmp(w[0], "crown")) {
        if (n != 2) { snprintf(err, errn, "usage-crown-down|up|press|long"); return -1; }
        if (!strcmp(w[1], "down")) { c->kind = IC_CROWN_DOWN; return 0; }
        if (!strcmp(w[1], "up") || !strcmp(w[1], "release")) { c->kind = IC_CROWN_UP; return 0; }
        if (!strcmp(w[1], "press")) { c->kind = IC_CROWN_PRESS; return 0; }
        if (!strcmp(w[1], "long") || !strcmp(w[1], "long-press")) { c->kind = IC_CROWN_LONG; return 0; }
        snprintf(err, errn, "usage-crown-down|up|press|long");
        return -1;
    }
    snprintf(err, errn, "unknown-command");
    return -1;
}

/* Line assembler: bytes in, whole lines out. A line longer than IC_MAXLINE is dropped up to its newline and reported once (IC_LINE_OVERFLOW).
 * A line that contains a NUL byte is reported as IC_LINE_BADBYTE (the text handed to the callback is not to be used: it is cut at the first NUL).
 * Overflow wins when both happen. A partial line stays in the buffer until its newline arrives (or the connection ends, when it is discarded
 * without effect). */
typedef enum { IC_LINE_OK = 0, IC_LINE_OVERFLOW, IC_LINE_BADBYTE } IcLineStatus;

typedef struct {
    char buf[IC_MAXLINE + 1];
    size_t n;
    bool overflow;
    bool badbyte;
} IcLineBuf;

typedef void (*IcLineFn)(void *ctx, const char *line, int status);

static inline void ic_feed(IcLineBuf *b, const char *data, size_t len, IcLineFn fn, void *ctx)
{
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch == '\n') {
            if (b->n && b->buf[b->n - 1] == '\r') { b->n--; }
            b->buf[b->n] = 0;
            fn(ctx, b->buf, b->overflow ? IC_LINE_OVERFLOW : b->badbyte ? IC_LINE_BADBYTE : IC_LINE_OK);
            b->n = 0;
            b->overflow = false;
            b->badbyte = false;
        } else if (b->overflow) {
            /* swallow */
        } else if (b->n >= IC_MAXLINE) {
            b->overflow = true;
            b->n = 0;
        } else {
            if (ch == 0) { b->badbyte = true; }
            b->buf[b->n++] = ch;
        }
    }
}

/* Tick arithmetic: the first tick boundary at or after ns, for a grid of tick_ns (> 0). */
static inline int64_t ic_ceil_tick(int64_t ns, int64_t tick_ns)
{
    return ((ns + tick_ns - 1) / tick_ns) * tick_ns;
}

/* Press log v2. Header: "# ours-input-log v2 carrier=hook|tick tick_ms=.. knob_step=.. tap_ms=.. long_ms=.. from_snapshot=0|1" (ic_log_header). One line per applied event, tab separated:
 *   <virtual ns at which it was applied> <TAB> <round> <TAB> knob <TAB> X <TAB> Y <TAB> # command     (a knob sample)
 *   <virtual ns> <TAB> <round> <TAB> crown <TAB> d|u <TAB> # command                                   (a crown edge)
 * A step change is one comment line "# knob-step <new> (was <old>) set at virtual <ns> ns, round <r>" (ic_log_step_comment); readers ignore it. A counts command
 * of more than IC_KNOB_SAMPLE_MAX counts is several knob lines with the same time and round, comment "# knob +<n> part <i>/<m>". A knob sample that the
 * sensor model dropped (its sample queue was full) is NOT an event line: it is the comment line "# knob sample dropped (sensor queue full) <x> <y> at virtual
 * <ns> ns, round <r>" (ic_log_drop_comment); readers ignore it.
 * round = the number of the round-robin round of the vCPU loop (the count of calls of the round hook since machine init done) that applied the
 * event; 0 for the tick carrier, which has no rounds. kind: 'k' knob sample (a = X, b = Y), 'd' crown down, 'u' crown up.
 * Returns the length written (snprintf semantics). */
static inline int ic_log_line(char *out, size_t n, int64_t at_ns, uint64_t round, char kind, int a, int b, const char *why)
{
    if (kind == 'k') {
        return snprintf(out, n, "%lld\t%llu\tknob\t%d\t%d\t# %s\n", (long long)at_ns, (unsigned long long)round, a, b, why);
    }
    return snprintf(out, n, "%lld\t%llu\tcrown\t%c\t# %s\n", (long long)at_ns, (unsigned long long)round, kind, why);
}

/* Press log v2 header line (with the newline; snprintf semantics). from_snapshot=1 when the session was started by an S4 snapshot load
 * (OURS_S4_LOAD): its round numbers count from the load, so a full-boot replay of that log cannot match and the replay loader refuses it. */
static inline int ic_log_header(char *out, size_t n, bool tick, int tick_ms, int step, int tap_ms, int long_ms, bool from_snap)
{
    return snprintf(out, n, "# ours-input-log v2 carrier=%s tick_ms=%d knob_step=%d tap_ms=%d long_ms=%d from_snapshot=%d\n",
                    tick ? "tick" : "hook", tick_ms, step, tap_ms, long_ms, from_snap ? 1 : 0);
}

/* Press log line for a step change (`knob step <n>`), a COMMENT line: it starts with "# knob-step " (never with "# ours-input-log ", which is the header),
 * so ic_parse_log_line returns 1 for it and the replay loader skips it. The replay needs no step: every knob sample line already holds its counts
 * (X), computed when the command was queued. The time and round are those of the main thread when the command was read (information only). */
static inline int ic_log_step_comment(char *out, size_t n, int64_t at_ns, uint64_t round, int old_step, int new_step)
{
    return snprintf(out, n, "# knob-step %d (was %d) set at virtual %lld ns, round %llu\n", new_step, old_step, (long long)at_ns, (unsigned long long)round);
}

/* Press log line for a knob sample the sensor model dropped because its sample queue was full, a COMMENT line like the step change: it starts
 * with "# knob sample dropped " (never with "# ours-input-log "), so ic_parse_log_line returns 1 for it and the replay loader skips it: the replay does
 * not inject the sample, and since a dropped sample changed no model state (the queue was full, nothing was pushed, no IRQ edge), the replay run is
 * the same run. It is written INSTEAD of the knob event line, so the number of knob event lines is the number of samples the guest could see.
 * x and y are the counts of the dropped sample; the time and round are those at which it was applied (the same numbers an event line would carry). */
static inline int ic_log_drop_comment(char *out, size_t n, int64_t at_ns, uint64_t round, int x, int y)
{
    return snprintf(out, n, "# knob sample dropped (sensor queue full) %d %d at virtual %lld ns, round %llu\n", x, y, (long long)at_ns, (unsigned long long)round);
}

/* What a header line says about a snapshot start: 1 = "from_snapshot=1", 0 = "from_snapshot=0" or no such field (a log of the build before the field
 * existed: not known to be from a snapshot), -1 = the field is there with another value. */
static inline int ic_header_from_snapshot(const char *line)
{
    const char *p = strstr(line, " from_snapshot=");

    if (!p) { return 0; }
    p += 15;
    if ((p[0] == '0' || p[0] == '1') && (p[1] == 0 || p[1] == ' ' || p[1] == '\n' || p[1] == '\r')) { return p[0] - '0'; }
    return -1;
}

/* One event of a press log, as read back for a replay run (OURS_INPUT_REPLAY). */
typedef struct { int64_t ns; uint64_t round; char kind; int a, b; } IcLogEv;

/* Parse one press-log line (without the newline). Returns 0 and fills *e for an event line, 1 for a blank or comment line, -1 for anything else
 * (unknown event word, missing field, trailing text before '#', a down/up letter other than d or u). */
static inline int ic_parse_log_line(const char *line, IcLogEv *e)
{
    char t[256], word[16];
    long long ns;
    unsigned long long round;
    int used = 0, a = 0, b = 0, k;
    char ud;
    const char *p;

    if (strlen(line) >= sizeof(t)) { return -1; }
    strcpy(t, line);
    p = strchr(t, '#');
    if (p) { t[p - t] = 0; }
    for (p = t; *p == ' ' || *p == '\t' || *p == '\r'; p++) { }
    if (!*p) { return 1; }
    k = sscanf(t, "%lld %llu %15s %n", &ns, &round, word, &used);
    if (k != 3 || ns < 0) { return -1; }
    if (!strcmp(word, "knob")) {
        if (sscanf(t + used, "%d %d %n", &a, &b, &k) != 2) { return -1; }
        used += k;
        e->kind = 'k';
    } else if (!strcmp(word, "crown")) {
        if (sscanf(t + used, "%c %n", &ud, &k) != 1 || (ud != 'd' && ud != 'u')) { return -1; }
        used += k;
        e->kind = ud;
    } else {
        return -1;
    }
    if (t[used]) { return -1; }
    e->ns = ns; e->round = round; e->a = a; e->b = b;
    return 0;
}

#endif
