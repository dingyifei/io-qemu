/* SPDX-License-Identifier: GPL-2.0-or-later */
/* H75 (OURS_UART0_*, EMU-ONLY harness option, default off): the pure logic of the AP UART0 console harness of hw/arm/best1700_uart.c.
 * libc only, no QEMU header, so that a host test can compile this very file.
 *
 * What is in here: the parser of the env script OURS_UART0_SCRIPT, the tick arithmetic, the TX chunk accumulator and the formatters of the
 * transcript log (OURS_UART0_LOG). What is NOT in here: any timer, file or device access (best1700_uart.c).
 *
 * Script syntax (style of OURS_KNOB_SCRIPT, "<virtual ms>:<value>,..."):
 *   OURS_UART0_SCRIPT="<ms>:<text>,<ms>:<text>,..."
 *   <ms>   unsigned decimal, 1..8 digits, whole virtual milliseconds (time in ns = ms * 1000000, the knob rule); entries in non-decreasing order.
 *   <text> the bytes to inject into the UART0 receive path, at least one byte. A raw byte is a printable ASCII character (0x20..0x7e) other than
 *          ',' and '%'; every other byte is written %HH (two hex digits, either case). A line terminator is therefore written %0D (CR) or %0A (LF)
 *          by the caller; the model adds none. ':' is allowed raw inside the text (only the first ':' of a token separates the time).
 * Strict by design: an empty token, a missing ':', a bad %HH, a raw control or non-ASCII byte, a decreasing time, an over-long entry or script
 * is an error and the machine does not start (a script that silently drops an entry would run another session than the one that was recorded).
 *
 * Delivery rule (the tick): a virtual-clock timer fires once per virtual millisecond on the grid k * 1000000 ns. At each firing with virtual time
 * `now`, every script entry whose time in ns is <= now and that has not been delivered is delivered, in order; host-typed bytes staged since the
 * previous firing are delivered as entries of the tick index floor(now / 1000000). A host entry therefore always carries the tick of the firing that
 * delivered it, and a script that names that tick is delivered at the same firing: this is what makes a recorded session replayable. */
#ifndef OURS_UART0_CORE_H
#define OURS_UART0_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define U0_TICK_NS          1000000LL
#define U0_MAX_ENTRIES      512u
#define U0_MAX_ENTRY_BYTES  1024u
#define U0_MAX_TOTAL_BYTES  65536u
#define U0_MAX_MS           86400000LL       /* 24 virtual hours: ms * 1000000 stays far below INT64_MAX */
#define U0_CHUNK_MAX        256u
#define U0_STAGE_MAX        4096u
#define U0_LINE_MAX         (2u * U0_MAX_ENTRY_BYTES + 64u)

typedef struct U0Entry {
    int64_t ms;
    uint32_t off;
    uint32_t len;
} U0Entry;

typedef struct U0Script {
    U0Entry e[U0_MAX_ENTRIES];
    unsigned n;
    unsigned next;                           /* first entry not yet delivered */
    uint32_t used;
    uint8_t data[U0_MAX_TOTAL_BYTES];
} U0Script;

static inline int u0_hexval(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static inline void u0_err(char *err, size_t en, unsigned idx, const char *what)
{
    if (err && en) {
        snprintf(err, en, "entry %u: %s", idx, what);
    }
}

/* Parse the env text into *sc (which the caller has zeroed or not: it is reset here). 0 = ok, -1 = error with a message in err. */
static inline int u0_script_parse(const char *s, U0Script *sc, char *err, size_t en)
{
    int64_t prev_ms = 0;

    memset(sc, 0, sizeof(*sc));
    if (!s || !*s) {
        u0_err(err, en, 0, "empty script");
        return -1;
    }
    for (;;) {
        unsigned idx = sc->n;
        int64_t ms = 0;
        unsigned digits = 0;
        uint32_t start = sc->used;

        if (sc->n == U0_MAX_ENTRIES) {
            u0_err(err, en, idx, "too many entries (limit 512)");
            return -1;
        }
        while (*s >= '0' && *s <= '9') {
            if (++digits > 8) {
                u0_err(err, en, idx, "time has more than 8 digits");
                return -1;
            }
            ms = ms * 10 + (*s - '0');
            s++;
        }
        if (digits == 0 || *s != ':') {
            u0_err(err, en, idx, "expected <ms>:<text>");
            return -1;
        }
        s++;
        if (ms > U0_MAX_MS) {
            u0_err(err, en, idx, "time above 86400000 ms");
            return -1;
        }
        if (idx > 0 && ms < prev_ms) {
            u0_err(err, en, idx, "time is before the previous entry");
            return -1;
        }
        while (*s && *s != ',') {
            unsigned char c = (unsigned char)*s;
            uint8_t b;

            if (c == '%') {
                int h = u0_hexval((unsigned char)s[1]);
                int l = h < 0 ? -1 : u0_hexval((unsigned char)s[2]);

                if (h < 0 || l < 0) {
                    u0_err(err, en, idx, "bad %HH escape");
                    return -1;
                }
                b = (uint8_t)(h * 16 + l);
                s += 3;
            } else if (c < 0x20 || c > 0x7e) {
                u0_err(err, en, idx, "raw control or non-ASCII byte (write it %HH)");
                return -1;
            } else {
                b = c;
                s++;
            }
            if (sc->used - start == U0_MAX_ENTRY_BYTES) {
                u0_err(err, en, idx, "more than 1024 bytes");
                return -1;
            }
            if (sc->used == U0_MAX_TOTAL_BYTES) {
                u0_err(err, en, idx, "script text above 65536 bytes");
                return -1;
            }
            sc->data[sc->used++] = b;
        }
        if (sc->used == start) {
            u0_err(err, en, idx, "empty text");
            return -1;
        }
        sc->e[sc->n].ms = ms;
        sc->e[sc->n].off = start;
        sc->e[sc->n].len = sc->used - start;
        sc->n++;
        prev_ms = ms;
        if (!*s) {
            return 0;
        }
        s++;                                  /* the ',' ; a trailing ',' leaves an empty token, which the next round rejects */
    }
}

static inline bool u0_script_due(const U0Script *sc, int64_t now_ns)
{
    return sc->next < sc->n && sc->e[sc->next].ms * 1000000LL <= now_ns;
}

/* The tick index (whole virtual ms) of a virtual time, and the first grid time strictly after it. */
static inline int64_t u0_tick_index(int64_t now_ns)
{
    return now_ns / U0_TICK_NS;
}

static inline int64_t u0_tick_next_ns(int64_t now_ns)
{
    return (now_ns / U0_TICK_NS + 1) * U0_TICK_NS;
}

/* Transcript log. One line per record, text only, no host time and no path:
 *   # u0log v1 tick_ns=1000000        (first line)
 *   TX <virtual ns of the first byte> <hex>   a run of transmitted bytes, closed at the next tick, at 256 bytes, or before an RX record
 *   RX <tick index = virtual ms> <hex>        bytes delivered into the receive path at that tick (script or host: the line does not say which) */
#define U0_LOG_HEADER "# u0log v1 tick_ns=1000000\n"

typedef struct U0Chunk {
    int64_t ns;
    uint32_t n;
    uint8_t b[U0_CHUNK_MAX];
} U0Chunk;

static inline size_t u0_hex(char *out, const uint8_t *b, size_t n)
{
    static const char hx[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[b[i] >> 4];
        out[2 * i + 1] = hx[b[i] & 15];
    }
    out[2 * n] = 0;
    return 2 * n;
}

/* Both formatters return the line length, or 0 if it does not fit in cap. */
static inline size_t u0_fmt_tx(char *out, size_t cap, const U0Chunk *c)
{
    int h = snprintf(out, cap, "TX %lld ", (long long)c->ns);
    size_t l;

    if (h < 0 || (size_t)h + 2 * c->n + 2 > cap) {
        return 0;
    }
    l = (size_t)h + u0_hex(out + h, c->b, c->n);
    out[l++] = '\n';
    out[l] = 0;
    return l;
}

static inline size_t u0_fmt_rx(char *out, size_t cap, int64_t tick_ms, const uint8_t *b, size_t n)
{
    int h = snprintf(out, cap, "RX %lld ", (long long)tick_ms);
    size_t l;

    if (h < 0 || (size_t)h + 2 * n + 2 > cap) {
        return 0;
    }
    l = (size_t)h + u0_hex(out + h, b, n);
    out[l++] = '\n';
    out[l] = 0;
    return l;
}

/* Add one transmitted byte at virtual time now_ns. Returns true when the chunk is full after the add and must be flushed by the caller. */
static inline bool u0_chunk_add(U0Chunk *c, int64_t now_ns, uint8_t byte)
{
    if (c->n == 0) {
        c->ns = now_ns;
    }
    c->b[c->n++] = byte;
    return c->n == U0_CHUNK_MAX;
}

#endif
