/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of the +d00 pulse in hw/arm/best1700_btc_baseband.c (the real file, included). It plays a register sequence of a
 * controller's sleep and wake: target 1 set and enabled, sleep, an early wake by a request from the other core, saved targets
 * written back, +d00 pulse, clock correction. The target is not yet due then. argv[1]: "keep" = its interrupt must come, at its own
 * time; "drop" = it must never come (run with OURS_BTC_RESTORE_DROPS_TIMERS=1, the old behaviour). */
#include "baseband_under_test.c"

int64_t shim_clock_ns; QEMUTimer shim_timers[64]; unsigned shim_timer_n, shim_unimp;
static Best1700BtcBaseband b;
static int line, fails;

bool ours_lenient_on(const char *d) { (void)d; return false; }
MemTxResult ours_lenient_access(const char *d, hwaddr o, bool w, uint64_t v) { (void)d; (void)o; (void)w; (void)v; return MEMTX_ERROR; }
MemTxResult ours_lenient_rd_site(const char *d, hwaddr o, uint64_t *v, MemTxResult r) { (void)d; (void)o; (void)v; return r; }
bool ours_air_enabled(void) { return true; }
bool ours_air_conn_active(void) { return false; }
bool ours_air_conn_owns_cs(uint32_t c) { (void)c; return false; }
bool ours_air_silent(void) { return false; }
void ours_air_silent_event(int64_t n) { (void)n; }
bool ours_air_central_connect_due(unsigned t, int64_t n) { (void)t; (void)n; return false; }
int64_t ours_air_conn_next_anchor(int64_t k) { return k; }
bool ours_air_adv_event(const uint8_t *e, size_t z, uint32_t o, unsigned i, int64_t n, unsigned *t) { (void)e; (void)z; (void)o; (void)i; (void)n; (void)t; return false; }
bool ours_air_connect(uint8_t *e, size_t z, unsigned *r, int64_t n, uint32_t s, uint32_t f) { (void)e; (void)z; (void)r; (void)n; (void)s; (void)f; return false; }
bool ours_air_conn_event(uint8_t *e, size_t z, uint32_t o, unsigned i, unsigned *r, int64_t a, uint32_t s, uint32_t f, int64_t n)
{ (void)e; (void)z; (void)o; (void)i; (void)r; (void)a; (void)s; (void)f; (void)n; return false; }
void ours_air_kick_note(const uint8_t *e, size_t z, uint32_t o, unsigned i, int64_t n, uint32_t s, uint32_t f) { (void)e; (void)z; (void)o; (void)i; (void)n; (void)s; (void)f; }
void ours_aes128_encrypt(const uint8_t k[16], const uint8_t in[16], uint8_t out[16]) { (void)k; (void)in; (void)out; }
void ours_timer_stats_dump(void) { }

#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void run_to(int64_t t)
{
    for (;;) {
        QEMUTimer *n = NULL;
        for (unsigned i = 0; i < shim_timer_n; i++) {
            QEMUTimer *q = &shim_timers[i];
            if (q->on && q->at <= t && q != b.et_hb && (!n || q->at < n->at)) { n = q; }
        }
        if (!n) { break; }
        shim_clock_ns = MAX(shim_clock_ns, n->at); n->on = false; n->cb(n->opaque);
    }
    shim_clock_ns = t;
}
static void wr(hwaddr o, uint32_t v)
{
    MemTxAttrs a = { 0 };
    CHECK(baseband_write(&b, o, v, 4, a) == MEMTX_OK, "write +%03x = %08x refused", (unsigned)o, v);
}

int main(int argc, char **argv)
{
    bool keep = argc > 1 && !strcmp(argv[1], "keep");
    const int64_t ms = 1000000;
    const uint32_t lpo = 32000;

    best1700_btc_baseband_init(&b, NULL, lpo, 312500);
    best1700_btc_baseband_set_irq(&b, &line);
    run_to(1 * ms);
    wr(0x100, CLOCK_UPDATE | 0x1b000);
    int64_t t0 = shim_clock_ns;
    /* target 1: 1000 ms ahead = 3200 half-slots, enabled */
    uint32_t slot = 0x1b000 + 3200;
    wr(0x0e8, slot); wr(0x0ec, 624); wr(0x020, 0x20); wr(0x018, 0x80ae);
    int64_t due = t0 + 1000 * ms;
    run_to(t0 + 100 * ms);
    /* sleep: deadline shortly before the target; a request from the other core wakes it 300 ms in */
    wr(0x034, 890 * 32); wr(0x030, 3 | SLEEP_START);
    CHECK(b.sleep_state == BEST1700_BTC_SLEEPING, "asleep");
    run_to(t0 + 400 * ms);
    best1700_btc_baseband_set_external_wake(&b, true);
    CHECK(b.sleep_state == BEST1700_BTC_NEEDS_CORRECTION && (b.irq_status & SLEEP_IRQ), "awake, correction needed");
    CHECK(b.sleep_elapsed == 300 * 32, "slept %u LPO cycles", b.sleep_elapsed);
    /* the wake path: saved targets back, then the pulse */
    wr(0x0e8, slot); wr(0x0ec, 624); wr(0xd00, 1);
    CHECK(b.targets[0].written == (keep ? 3 : 0), "target 1 after the pulse: written=%u", b.targets[0].written);
    CHECK(b.irq_status & SLEEP_IRQ, "the sleep interrupt survives the pulse");
    wr(0x020, SLEEP_IRQ);
    /* 300 ms = 600000 half-us = 960 slots */
    wr(0x040, 624); wr(0x044, CORRECTION_DELTA | 960); wr(0x030, 3 | CORRECTION_START);
    run_to(shim_clock_ns + 1 * ms);
    CHECK(b.sleep_state == BEST1700_BTC_AWAKE && (b.irq_status & CORRECTION_IRQ), "corrected");
    wr(0x020, CORRECTION_IRQ);
    CHECK(!(b.irq_status & 0x20), "target 1 is not due yet");
    CHECK(timer_pending(b.targets[0].timer) == keep, "target 1 armed after the correction: %d", timer_pending(b.targets[0].timer));
    run_to(due - 1 * ms);
    CHECK(!(b.irq_status & 0x20), "target 1 not before its time");
    run_to(due + 1 * ms);
    CHECK(!!(b.irq_status & 0x20) == keep && line == keep, "target 1's interrupt at its time: %d", !!(b.irq_status & 0x20));
    run_to(due + 5000 * ms);
    CHECK(!!(b.irq_status & 0x20) == keep, "5 s later");
    /* a disabled target must stay silent in both modes */
    wr(0x020, 0x20); wr(0x018, 0x808e);
    wr(0x0e8, (slot + 32000) & SLOT_MASK); wr(0xd00, 1); run_to(shim_clock_ns + 20000 * ms);
    CHECK(line == 0, "a masked target raises no interrupt");
    CHECK(shim_unimp == 0, "%u unimplemented accesses", shim_unimp);
    printf("restore pulse (%s): %d failed\n", keep ? "keep" : "drop", fails);
    return fails != 0;
}
