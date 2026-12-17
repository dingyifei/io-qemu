/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of hw/arm/ours_btc_air.c (the virtual central) against hostile exchange memory and hostile peripheral PDUs.
 * The exchange memory is what the guest firmware writes, so every offset, length and index read from it is guest-controlled.
 * The test builds the file in one translation unit with small stand-ins for the QEMU headers (tests/ours/shim) and ASan + UBSan,
 * and uses buffers of exactly the size the model is told, so an access one byte past the end is an ASan report.
 * Synthetic values only; no firmware bytes. Build and run: tests/ours/run-air-test.sh  (exit 0 = pass). */
#include <limits.h>
#include "air_under_test.c"

unsigned shim_log_calls;
void ours_nand_export(const char *path) { (void)path; }   /* the OTA sender's snapshot hook: nothing to export in a host test */
int64_t shim_clock_ns = 1000000000;

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint32_t rs = 0x2545f491u;
static uint32_t rnd(void)
{
    rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5;
    return rs;
}

static uint8_t *em;
static size_t sz;
static const uint32_t ET = 0x20;    /* event table; below CS_BASE */

/* test helper: a write past the end is skipped (the test builds hostile memory, it must not be the one that overruns) */
static void w16(uint32_t off, unsigned v) { if ((uint64_t)off + 2 <= sz) { stw_le_p(em + off, (uint16_t)v); } }

/* a fresh exchange memory of exactly n bytes, central state reset, the connection active but not yet learnt */
static void fresh(size_t n)
{
    free(em);
    em = calloc(1, n);
    sz = n;
    memset(&cn, 0, sizeof(cn));
    cn.active = true;
    cn.interval_ns = 24 * 1250000;
    cn.anchor0_ns = 1000;
    gc_reset();
    shim_clock_ns = 1000000000;
}

static void ring_bufs(void)
{
    for (unsigned i = 0; i < RING_N; i++) {
        uint32_t d = RING_OFF + 0x20 * i;
        if (d + 0x20 <= sz && 0x4000 + 0x100 * i + 0x100 <= sz) {
            w16(d, 0);
            w16(d + 0x14, (0x4000 + 0x100 * i) / 2);
        }
    }
}

/* entry idx of the event table points at connection structure cs (format 3, our access address) */
static void put_conn(unsigned idx, uint32_t cs)
{
    w16(ET + 0x10 * idx, 2);
    w16(ET + 0x10 * idx + 8, cs / 8);
    if (cs + 0x14 <= sz) {
        w16(cs, 3);
        w16(cs + 0x0e, 0x9e1b);
        w16(cs + 0x10, 0x5082);
    }
}

/* a peripheral PDU in descriptor d: payload at pp, header hdr */
static void put_pdu(uint32_t d, uint32_t pp, unsigned hdr, const uint8_t *pl, unsigned n)
{
    w16(d, 0);
    w16(d + 2, hdr);
    w16(d + 4, pp / 2);
    if (pl && pp + n <= sz) {
        memcpy(em + pp, pl, n);
    }
}

static bool event(void)
{
    unsigned ridx = 0;
    return ours_air_conn_event(em, sz, ET, 0, &ridx, 1000, 5, 6, shim_clock_ns);
}

/* the event must be refused and must change nothing */
static bool refused_unchanged(void)
{
    uint8_t *snap = malloc(sz);
    bool ok;

    memcpy(snap, em, sz);
    ok = !event() && !memcmp(snap, em, sz);
    free(snap);
    return ok;
}

static void hostile_conn(void)
{
    const uint32_t S = 0x10000;

    /* a valid connection structure first, so that the test cases below differ from it in one thing */
    fresh(S); ring_bufs();
    put_conn(0, CS_BASE + 3 * CS_STRIDE);
    put_pdu(D_BASE + D_STRIDE * 3, 0x3000, 1 | (0 << 8), NULL, 0);
    CHECK(event());
    CHECK(cn.cs == CS_BASE + 3 * CS_STRIDE && cn.a == 3);

    /* the structure pointer is below the first slot. This case is refused by the slot-grid test (0x100 is not on the grid): the explicit
     * cs < CS_BASE guard is redundant with it (every value below CS_BASE is off the grid or wraps to a slot beyond CONN_SLOTS), so this
     * case does not test that guard alone. */
    fresh(S); ring_bufs(); put_conn(0, 0x100);
    CHECK(refused_unchanged());
    CHECK(cn.cs == 0);
    /* not on the slot grid */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 8);
    CHECK(refused_unchanged());
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + CS_STRIDE + 0x58);
    CHECK(refused_unchanged());
    /* at the end of the exchange memory */
    fresh(S); ring_bufs(); put_conn(0, S - 0x40);
    CHECK(refused_unchanged());
    fresh(S); ring_bufs(); put_conn(0, S - CS_STRIDE);
    CHECK(refused_unchanged());
    /* a slot number beyond the layout (the slot would overlap the RX ring) */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 32 * CS_STRIDE);
    CHECK(refused_unchanged());
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 40 * CS_STRIDE);
    CHECK(refused_unchanged());
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 31 * CS_STRIDE);   /* the last slot is allowed */
    CHECK(event());
    /* a valid slot whose TX descriptor lies beyond a small exchange memory */
    fresh(0x2000); ring_bufs(); put_conn(0, CS_BASE + 31 * CS_STRIDE);
    CHECK(refused_unchanged());
    /* a connection structure already learnt, then the entry moves */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
    CHECK(event());
    w16(ET + 8, 0x1fff);   /* structure pointer 0xfff8 */
    CHECK(refused_unchanged());
    w16(ET + 8, 0x0010);
    CHECK(refused_unchanged());
    /* state that came from a snapshot: a bad slot number or descriptor toggle */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
    CHECK(event());
    cn.a = 0xffffff00u; cn.txn = 0;
    CHECK(event() && cn.a == 3);
    cn.txn = 7;
    CHECK(refused_unchanged());
    /* descriptor pointers past the end, lengths over the 40-byte limit: the PDU is not copied, nothing is read past the end */
    for (unsigned k = 0; k < 6; k++) {
        static const struct { uint32_t pp; unsigned len; } c[6] = {
            { 0x1fffe, 40 }, { 0xfff0, 40 }, { 0x3000, 41 }, { 0x3000, 255 }, { S - 20, 40 }, { S - 40, 40 } };
        fresh(S); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
        put_pdu(D_BASE + D_STRIDE * 3, c[k].pp, 3 | (c[k].len << 8), NULL, 0);
        (void)event();
    }
    /* the event table itself: entry index and table offset out of range */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
    {
        unsigned ridx = 0;
        CHECK(!ours_air_conn_event(em, sz, ET, 16, &ridx, 1000, 5, 6, 1));
        CHECK(!ours_air_conn_event(em, sz, ET, 4000, &ridx, 1000, 5, 6, 1));
        CHECK(!ours_air_conn_event(em, sz, 0xfffffff8u, 0, &ridx, 1000, 5, 6, 1));
        CHECK(!ours_air_conn_event(em, sz, 0xfffffff0u, 15, &ridx, 1000, 5, 6, 1));
        CHECK(!ours_air_conn_event(em, sz, S - 8, 0, &ridx, 1000, 5, 6, 1));
        ours_air_kick_note(em, sz, 0xfffffff8u, 0, 1, 1, 1);
        ours_air_kick_note(em, sz, S - 8, 0, 1, 1, 1);
        ours_air_kick_note(em, sz, ET, 15, 1, 1, 1);
    }
    /* the table offset wraps in 32 bits: entry 15 of a table at 0xfffffff0 would be entry 0xe0 of the memory, which here holds a VALID
     * connection entry. Only the e < et_off guard keeps the event from running on it. */
    fresh(S); ring_bufs(); put_conn(3, CS_BASE + 3 * CS_STRIDE);   /* ET + 0x30 */
    w16(0xe0, 2); w16(0xe0 + 8, (CS_BASE + 3 * CS_STRIDE) / 8);
    {
        unsigned ridx = 0;
        CHECK(!ours_air_conn_event(em, sz, 0xfffffff0u, 15, &ridx, 1000, 5, 6, 1));
        CHECK(cn.cs == 0);
        CHECK(ours_air_conn_event(em, sz, 0x10, 13, &ridx, 1000, 5, 6, 1));   /* the same entry reached honestly: ET 0x10 + 13 * 0x10 = 0xe0 */
        CHECK(cn.cs == CS_BASE + 3 * CS_STRIDE);
    }
    /* the RX ring: the firmware's buffer pointer is past the end, or missing */
    fresh(S); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
    for (unsigned i = 0; i < RING_N; i++) { w16(RING_OFF + 0x20 * i + 0x14, 0xffff); }
    CHECK(event());                              /* the event runs, the central's PDU is dropped */
    CHECK(!(lduw_le_p(em + RING_OFF) & 0x8000)); /* and no ring slot was marked full */
    for (unsigned i = 0; i < RING_N; i++) { w16(RING_OFF + 0x20 * i + 0x14, 0); }
    CHECK(event());
    CHECK(!(lduw_le_p(em + RING_OFF) & 0x8000));
    {
        unsigned ridx = 0;
        uint8_t p[1] = { 0 };
        CHECK(!ring_put(em, 0x18d0, &ridx, 0, p, 1, 0, 0, 0));   /* the ring does not fit */
    }
}

static void hostile_adv(void)
{
    const uint32_t S = 0x10000;
    unsigned type = 0xff;

    fresh(S); ring_bufs();
    /* a legacy advertising entry: ET mode 2, CS format 4, descriptor with a 6 + 3 byte PDU */
    w16(ET, 2); w16(ET + 8, 0x2000 / 8);
    w16(0x2000, 4); w16(0x2000 + 0x24, 0x2200 / 8); w16(0x2000 + 0x36, 7 << 5);
    w16(0x2200 + 2, 0x0100 * 9 | 0); w16(0x2200 + 4, 0x2300 / 2);
    CHECK(ours_air_adv_event(em, sz, ET, 0, 7, &type));
    /* the descriptor / payload pointers past the end, a PDU shorter than the address */
    w16(0x2200 + 4, 0xffff);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(0x2200 + 4, (S - 2) / 2);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(0x2200 + 4, 0x2300 / 2); w16(0x2200 + 2, 0x0500);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(0x2200 + 2, 0xff00 | 0);   /* the longest PDU: 255 bytes */
    w16(0x2200 + 4, (S - 300) / 2);
    CHECK(ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(0x2000 + 0x24, 0xffff);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(0x2000 + 0x24, (S - 8) / 8);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(ET + 8, 0xffff);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    w16(ET + 8, (S - 0xb0 + 8) / 8);
    CHECK(!ours_air_adv_event(em, sz, ET, 0, 7, &type));
    /* the table offset wraps around the 32-bit range, or the index is out of range */
    CHECK(!ours_air_adv_event(em, sz, 0xfffffff8u, 0, 7, &type));
    CHECK(!ours_air_adv_event(em, sz, 0xfffffff0u, 15, 7, &type));
    CHECK(!ours_air_adv_event(em, sz, S - 8, 0, 7, &type));
    CHECK(!ours_air_adv_event(em, sz, ET, 16, 7, &type));
    CHECK(!ours_air_adv_event(em, 8, ET, 0, 7, &type));
}

/* hostile peripheral PDUs: exact-size heap buffers, random bytes, to every handler that reads them */
static uint8_t *exact(unsigned n)
{
    uint8_t *p = malloc(n ? n : 1);
    for (unsigned i = 0; i < n; i++) { p[i] = rnd() >> 7; }
    return p;
}

static void hostile_handlers(unsigned rounds)
{
    for (unsigned r = 0; r < rounds; r++) {
        unsigned n = rnd() % 49;
        uint8_t *p = exact(n);

        if (n >= 5 && (rnd() & 1)) {   /* a plausible L2CAP header: the length field and the channel */
            unsigned l2 = (rnd() & 3) ? (n - 4) : (rnd() % 60);
            p[0] = l2 & 0xff; p[1] = l2 >> 8;
            p[2] = (rnd() & 1) ? 4 : 6; p[3] = 0;
        }
        fresh(0x10000);
        cn.active = true;
        gc.enabled = true; gc.state = 1 + rnd() % 8; gc.awaiting = rnd() & 1; gc.cur = rnd() & 0xffff;
        gc.svc_end = rnd() & 0xffff; gc.h_notify = (rnd() & 1) ? ((p[n > 6 ? 5 : 0]) | (n > 6 ? p[6] << 8 : 0)) : rnd() & 0xff;
        gc.h_data = rnd() & 0xffff;
        smp.enabled = rnd() & 1; smp.state = rnd() % 6; smp.have_sconf = rnd() & 1; smp.keysize = rnd() % 40;   /* above 16 only a snapshot can do that: the clamp below must catch it */
        smp.dist = rnd() & 1; smp.dist_sent = rnd() & 1;
        enc.enabled = rnd() & 1; enc.state = rnd() % 8; enc.use_stk = rnd() & 1; enc.keys_ok = rnd() & 1;
        app.enabled = rnd() & 1; app.state = rnd() % 7; app.synctime = rnd() & 1;
        if (rnd() & 1) { smp.state = S_RAND; smp.have_sconf = true; }
        air_clamp_loaded_state();   /* what a snapshot load does before anything else runs */
        switch (rnd() % 5) {
        case 0: central_att(p, n); break;
        case 1: central_answer(p, n, 5); break;
        case 2: if (n >= 1) { gc_on_att(p, n); } break;
        case 3: if (n >= 1) { smp_on(p, n); } break;
        default: app_rx(p, n); break;
        }
        free(p);
    }
}

/* an application stream: well-formed frames with random flags, selectors and TLV bodies, cut at random places */
static void hostile_app_stream(unsigned rounds)
{
    for (unsigned r = 0; r < rounds; r++) {
        uint8_t f[200];
        unsigned L = 4 + rnd() % 60, total = L + 6, T = rnd() & 0xff, i;
        uint16_t crc;
        unsigned cut;
        uint8_t *p;

        fresh(0x4000);
        app.enabled = true; app.synctime = true; app.state = (rnd() & 1) ? A_VER : A_AUTH;
        memcpy(app.P, app_P, 6);
        f[0] = 0xaa; f[1] = 0x55; f[2] = L >> 8; f[3] = L & 0xff; f[4] = rnd(); f[5] = rnd(); f[6] = T;
        for (i = 7; i < 4 + L; i++) { f[i] = rnd() >> 5; }
        if (rnd() & 1) { f[7 + ((T >> 1) & 1) + ((T > 0x7f) ? 4 : 0)] = (rnd() & 1) ? 0x10 : 0x0f; }
        if (rnd() & 1) { f[4 + 4 + ((T >> 1) & 1) + ((T & 4) ? 4 : 0)] = (rnd() & 1) ? 0x11 : 0x19; }
        crc = crc16_xmodem(f + 4, L);
        f[4 + L] = crc >> 8; f[5 + L] = crc & 0xff;
        cut = (rnd() & 3) ? total : rnd() % (total + 1);
        p = malloc(cut ? cut : 1);
        memcpy(p, f, cut);
        /* the stream goes through the same buffer in chunks of at most 40 bytes, as the connection delivers it */
        for (unsigned o = 0; o < cut;) {
            unsigned c = cut - o > 36 ? 36 : cut - o;
            uint8_t *q = malloc(c);
            memcpy(q, p + o, c);
            app_rx(q, c);
            free(q);
            o += c;
        }
        free(p);
    }
}

/* whole events with random exchange memory around a valid connection */
static void hostile_events(unsigned rounds)
{
    static const size_t sizes[] = { 0x10000, 0x2000, 0x1900, 0x20000, 0x2700 };

    for (unsigned r = 0; r < rounds; r++) {
        size_t n = sizes[rnd() % G_N_ELEMENTS(sizes)];
        unsigned slot = rnd() % 36;
        uint32_t cs = CS_BASE + slot * CS_STRIDE + ((rnd() % 8 == 0) ? (rnd() % 0xb0) & ~7u : 0);
        uint32_t d = D_BASE + D_STRIDE * slot + 0x10 * (rnd() & 1);
        uint8_t pl[48];

        if (rnd() % 11 == 0) { cs = rnd() & 0x7fff8; }
        fresh(n);
        ring_bufs();
        put_conn(0, cs);
        for (unsigned i = 0; i < sizeof(pl); i++) { pl[i] = rnd() >> 9; }
        if (rnd() & 1) { pl[2] = 4; pl[3] = 0; pl[0] = rnd() % 30; pl[1] = 0; }
        put_pdu(d, (rnd() % 4) ? 0x3000 : (rnd() & 0x1fffe), (rnd() & 3) | ((rnd() % 64) << 8), pl, sizeof(pl));
        if (rnd() & 1) { w16(d + 0x10, rnd()); }
        if (cs + 0x60 <= n) { w16(cs + 0x18, rnd()); w16(cs + 2, rnd()); }
        gc.state = 1 + rnd() % 8; gc.start_event = 0;
        app.enabled = rnd() & 1; smp.enabled = rnd() & 1; enc.enabled = rnd() & 1;
        if (rnd() % 3 == 0) {   /* the encrypted link: keys installed, the firmware's TX/RX encrypt flags random, full-size queued PDUs */
            enc.keys_ok = true; enc.check_keys = rnd() & 1; enc.p2c_ctr = rnd(); enc.c2p_ctr = rnd();
            for (unsigned i = 0; i < sizeof(enc.sk); i++) { enc.sk[i] = rnd() >> 3; }
            for (unsigned i = 0; i < sizeof(enc.iv); i++) { enc.iv[i] = rnd() >> 3; }
            if (cs + 0x60 <= n) { w16(cs + 2, (rnd() & 7) | (rnd() & 0xfff8)); }
            for (unsigned i = 0, q = rnd() % 10; i < q; i++) {
                uint8_t qd[40];
                for (unsigned j = 0; j < sizeof(qd); j++) { qd[j] = rnd() >> 6; }
                central_queue(1 + rnd() % 3, qd, (rnd() & 1) ? sizeof(qd) : rnd() % 41);
            }
        }
        for (unsigned k = 0; k < 3; k++) {
            unsigned ridx = rnd() % 8;
            (void)ours_air_conn_event(em, sz, (rnd() % 9) ? ET : (rnd() & 0xffff), rnd() % 20, &ridx, 1000 + k, 5, 6, shim_clock_ns + k);
            ours_air_kick_note(em, sz, ET, rnd() % 20, 1, 1, 1);
            for (unsigned i = 0; i < RING_N; i++) { if (RING_OFF + 0x20 * i + 2 <= sz) { w16(RING_OFF + 0x20 * i, 0); } }
        }
    }
}

/* the CONNECT_IND: a ring that is full or too small, and a state loaded from a snapshot */
static void connect_and_snapshot(void)
{
    unsigned ridx = 0;

    fresh(0x10000); ring_bufs();
    CHECK(ours_air_connect(em, sz, &ridx, 1000000, 5, 6));
    CHECK(cn.active && cn.events == 0 && cn.qn == 0);
    for (unsigned i = 0; i < RING_N; i++) { w16(RING_OFF + 0x20 * i, 0x8000); }   /* every ring slot full */
    ridx = 0;
    CHECK(!ours_air_connect(em, sz, &ridx, 1000000, 5, 6));
    fresh(0x1800); ridx = 0;                                                      /* a memory too small for the ring */
    CHECK(!ours_air_connect(em, sz, &ridx, 1000000, 5, 6));
    fresh(RING_OFF + 0x20); ridx = 0;
    (void)ours_air_connect(em, sz, &ridx, 1000000, 5, 6);

    /* a damaged snapshot: the counters that index buffers are clamped when the state is loaded */
    fresh(0x10000); ring_bufs();
    cn.qn = 99; for (unsigned i = 0; i < G_N_ELEMENTS(cn.q); i++) { cn.q[i].len = 200; }
    app.txlen = 5000; app.txoff = 9000; app.rxlen = 70000;
    air_clamp_loaded_state();
    CHECK(cn.qn <= G_N_ELEMENTS(cn.q) && cn.q[0].len <= sizeof(cn.q[0].data));
    CHECK(app.txlen <= sizeof(app.tx) && app.txoff <= app.txlen && app.rxlen <= sizeof(app.rx));
}

/* the rest of the saved state: a key size above 16, a zero interval of an active connection, an unterminated text, a negative time base */
static void snapshot_hostile(void)
{
    uint8_t d[17], R[16], out[16], f[64];
    const char *req = "{\"cmd\":\"sync_time\"}";

    /* key size 17 with a Pairing Random whose confirm matches: 16 - keysize would wrap and the STK loop would run off smp.stk */
    fresh(0x10000);
    memset(&smp, 0, sizeof(smp));
    smp.enabled = true; smp.state = S_RAND; smp.have_sconf = true; smp.keysize = 17;
    for (unsigned i = 0; i < 16; i++) { R[i] = 0x30 + i; }
    smp_confirm(R, out); memcpy(smp.sconf, out, 16);
    air_clamp_loaded_state();
    CHECK(smp.keysize == 16);
    d[0] = 0x04; rev16(d + 1, R);
    smp_on(d, 17);
    CHECK(smp.state == S_DONE && smp.have_stk);
    smp.keysize = 0xffffffffu;   /* the extreme value too */
    air_clamp_loaded_state();
    CHECK(smp.keysize == 16);

    /* an active connection with interval 0: the clamp drops it; without the clamp the anchor arithmetic must still not divide by zero */
    fresh(0x10000); ring_bufs(); put_conn(0, CS_BASE + 3 * CS_STRIDE);
    cn.interval_ns = 0;
    CHECK(ours_air_conn_next_anchor(123456789) == 123456789);
    CHECK(event());                      /* the event runs and logs: the log line divides by the interval */
    air_clamp_loaded_state();
    CHECK(!cn.active && cn.interval_ns > 0);
    cn.active = true; cn.interval_ns = INT64_MAX; air_clamp_loaded_state();
    CHECK(!cn.active && cn.interval_ns > 0 && cn.interval_ns <= 3200 * 1250000ll);
    cn.active = true; cn.interval_ns = 24 * 1250000; cn.anchor0_ns = INT64_MIN; air_clamp_loaded_state();
    CHECK(!cn.active && cn.anchor0_ns == 0);
    memset(&cn, 0, sizeof(cn)); air_clamp_loaded_state();   /* the state before any connection stays as it is */
    CHECK(!cn.active && cn.interval_ns == 0);
    fresh(0x1000);
    CHECK(cn.active && cn.interval_ns == 24 * 1250000);
    air_clamp_loaded_state();                               /* a valid connection is not touched */
    CHECK(cn.active && cn.interval_ns == 24 * 1250000 && cn.anchor0_ns == 1000);

    /* the saved text array: not terminated */
    memset(app.du_widgets, 'A', sizeof(app.du_widgets));
    air_clamp_loaded_state();
    CHECK(memchr(app.du_widgets, 0, sizeof(app.du_widgets)) != NULL);
    CHECK(strlen(app.du_widgets) < sizeof(app.du_widgets));

    /* a dashboard frame that would exceed the one-byte length: refused, nothing queued */
    fresh(0x10000);
    memset(&app, 0, sizeof(app));
    app.enabled = true; app.state = A_AUTHED; app.dashupd = true; app.observe = 250; app.du_mode = INT_MAX;
    memset(app.du_widgets, '7', sizeof(app.du_widgets) - 1);
    app_tick();
    CHECK(app.du_sent && app.txlen == 0);
    /* and the ordinary one is sent */
    memset(&app, 0, sizeof(app));
    app.enabled = true; app.state = A_AUTHED; app.dashupd = true; app.observe = 250; app.du_mode = 2;
    snprintf(app.du_widgets, sizeof(app.du_widgets), "1,2,6");
    app_tick();
    CHECK(app.du_sent && app.txlen > 16 && app.tx[13] <= 127 && app.tx[13] == app.txlen - 16);   /* the length byte equals the JSON length */

    /* the sync_time reply: a time base from a snapshot that lies in the future would make the number 20 digits long (a 128-byte text) */
    fresh(0x10000);
    memset(&app, 0, sizeof(app));
    app.enabled = true; app.synctime = true; app.st_count = 1; app.st_t0 = INT64_MAX / 2;
    memset(f, 0, sizeof(f));
    f[2] = 0; f[3] = 4 + (unsigned)strlen(req); f[7] = 0x0f;
    memcpy(f + 8, req, strlen(req));
    shim_clock_ns = 5000000000ll;
    app_on_frame(f, 6 + 4 + (unsigned)strlen(req));
    CHECK(app.txlen > 18 && app.tx[13] <= 127 && app.tx[13] == app.txlen - 18);   /* a one-byte varint that is right */

    /* a frame whose flags put the business byte past its end is dropped: no ACK, no reply, no state change */
    fresh(0x10000);
    memset(&app, 0, sizeof(app));
    app.enabled = true; app.synctime = true;
    memset(f, 0, sizeof(f));
    f[2] = 0; f[3] = 4; f[6] = 0xff;     /* flags: address bytes and ACK request, business byte at offset 12 */
    app_on_frame(f, 10);
    CHECK(app.txlen == 0 && app.st_count == 0 && cn.qn == 0);
}

/* ===================== the AMS peer (OURS_AIR_AMS) ===================== */
/* Independent oracles: the AMS service and Entity Update UUIDs written out byte by byte from Apple's AMS Specification
 * (little-endian, as on air), not derived from the model's strings. */
static const uint8_t oracle_ams[16] = { 0xdc, 0xf8, 0x55, 0xad, 0x02, 0xc5, 0xf4, 0x8e, 0x3a, 0x43, 0x36, 0x0f, 0x2b, 0x50, 0xd3, 0x89 };
static const uint8_t oracle_eu[16] = { 0x02, 0xc1, 0x96, 0xba, 0x92, 0xbb, 0x0c, 0x9a, 0x1f, 0x41, 0x8d, 0x80, 0xce, 0xab, 0x7c, 0x2f };

static uint8_t rsp[48][32];
static unsigned rsp_len[48], nrsp;

/* one ATT request from the "glasses" (a, n bytes) through central_att; then the server's queue is drained and the central's LL queue
 * emptied into rsp[] (ATT payloads, L2CAP header checked and stripped) */
static void collect(void)
{
    nrsp = 0;
    for (unsigned guard = 0; guard < 64 && (cn.qn || ams.sqn); guard++) {
        ams_drain();
        while (cn.qn) {
            CPdu *q = &cn.q[0];
            if (nrsp < 48 && q->llid == 2 && q->len >= 5 && q->data[2] == 4 && q->data[3] == 0 && q->data[0] == q->len - 4) {
                memcpy(rsp[nrsp], q->data + 4, q->len - 4); rsp_len[nrsp] = q->len - 4; nrsp++;
            }
            memmove(&cn.q[0], &cn.q[1], (cn.qn - 1) * sizeof(cn.q[0])); cn.qn--;
        }
    }
}
static void req(const uint8_t *a, unsigned n)
{
    uint8_t p[64];
    p[0] = n; p[1] = 0; p[2] = 4; p[3] = 0;
    memcpy(p + 4, a, n);
    central_att(p, 4 + n);
    collect();
}
static bool is_err(unsigned i, unsigned op, unsigned h, unsigned code)
{
    return i < nrsp && rsp_len[i] == 5 && rsp[i][0] == 1 && rsp[i][1] == op && (rsp[i][2] | rsp[i][3] << 8) == h && rsp[i][4] == code;
}
static bool is_eu(unsigned i, unsigned ent, unsigned attr, unsigned flags, const char *val)
{
    size_t l = strlen(val);
    return i < nrsp && rsp_len[i] == 6 + l && rsp[i][0] == 0x1b && rsp[i][1] == 0x34 && rsp[i][2] == 0 && rsp[i][3] == ent && rsp[i][4] == attr &&
           rsp[i][5] == flags && !memcmp(rsp[i] + 6, val, l);
}
static bool eu_prefix(unsigned i, unsigned ent, unsigned attr, const char *pre)
{
    size_t l = strlen(pre);
    return i < nrsp && rsp_len[i] >= 6 + l && rsp[i][0] == 0x1b && rsp[i][1] == 0x34 && rsp[i][3] == ent && rsp[i][4] == attr && !memcmp(rsp[i] + 6, pre, l);
}
static void wr(unsigned h, const uint8_t *v, unsigned vl)
{
    uint8_t a[32] = { 0x12, h & 0xff, h >> 8 };
    memcpy(a + 3, v, vl);
    req(a, 3 + vl);
}

static void ams_start(const char *script)
{
    const char *bad = "";
    ams_st = 0;
    setenv("OURS_AIR_AMS", "1", 1);
    if (script) { setenv("OURS_AIR_AMS_SCRIPT", script, 1); } else { unsetenv("OURS_AIR_AMS_SCRIPT"); }
    CHECK(ams_on());
    CHECK(ams_init(&bad));
    fresh(0x10000);
    CHECK(ams.inited && ams.cccd_eu == 0 && ams.sqn == 0);
}

static void ams_off_unchanged(void)
{
    /* with the switch off every request keeps the old error answer: Write Request 0x03, discovery 0x0a */
    static const uint8_t w[4] = { 0x12, 0x31, 0x00, 0x41 }, g[7] = { 0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28 };
    ams_st = 0; unsetenv("OURS_AIR_AMS");
    fresh(0x10000);
    CHECK(!ams_on());
    req(w, 4); CHECK(nrsp == 1 && is_err(0, 0x12, 0x31, 0x03));
    req(g, 7); CHECK(nrsp == 1 && is_err(0, 0x10, 0x01, 0x0a));
    setenv("OURS_AIR_AMS", "0", 1); ams_st = 0;
    CHECK(!ams_on());
    req(w, 4); CHECK(nrsp == 1 && is_err(0, 0x12, 0x31, 0x03));
    setenv("OURS_AIR_AMS", "", 1); ams_st = 0;
    CHECK(!ams_on());
    unsetenv("OURS_AIR_AMS"); ams_st = 0;
}

static void ams_discovery(void)
{
    uint8_t g[7] = { 0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28 }, t[7] = { 0x08, 0x20, 0x00, 0x28, 0x00, 0x03, 0x28 };
    uint8_t fi[5] = { 0x04, 0x23, 0x00, 0x23, 0x00 }, fv[23] = { 0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28 };
    ams_start(NULL);
    req(g, 7);   /* the GATT service first: 16-bit entries only */
    CHECK(nrsp == 1 && rsp_len[0] == 8 && rsp[0][0] == 0x11 && rsp[0][1] == 6 && rsp[0][2] == 0x01 && rsp[0][4] == 0x04 && rsp[0][6] == 0x01 && rsp[0][7] == 0x18);
    g[1] = 0x05; req(g, 7);
    CHECK(nrsp == 1 && rsp_len[0] == 22 && rsp[0][0] == 0x11 && rsp[0][1] == 20 && rsp[0][2] == 0x20 && rsp[0][4] == 0x28);
    CHECK(nrsp == 1 && rsp[0][6 + 15] == 0x79 && rsp[0][6 + 14] == 0x05 && rsp[0][6] == 0xd0);   /* 7905F431-...-4B1E122D00D0 */
    g[1] = 0x29; req(g, 7);
    CHECK(nrsp == 1 && rsp_len[0] == 22 && rsp[0][2] == 0x2f && rsp[0][4] == 0x37 && !memcmp(rsp[0] + 6, oracle_ams, 16));
    g[1] = 0x38; req(g, 7); CHECK(nrsp == 1 && is_err(0, 0x10, 0x38, 0x0a));
    g[1] = 0; req(g, 7); CHECK(nrsp == 1 && is_err(0, 0x10, 0, 0x01));
    g[1] = 1; g[5] = 0x03; req(g, 7); CHECK(nrsp == 1 && is_err(0, 0x10, 1, 0x10));   /* not a grouping type */
    /* characteristics */
    req(t, 7);
    CHECK(nrsp == 1 && rsp_len[0] == 23 && rsp[0][0] == 0x09 && rsp[0][1] == 21 && rsp[0][2] == 0x21 && rsp[0][4] == 0x10 && rsp[0][5] == 0x22);
    t[1] = 0x33; t[3] = 0x37; req(t, 7);
    CHECK(nrsp == 1 && rsp[0][2] == 0x33 && rsp[0][4] == 0x18 && rsp[0][5] == 0x34 && !memcmp(rsp[0] + 7, oracle_eu, 16));
    t[1] = 0x37; req(t, 7); CHECK(nrsp == 1 && is_err(0, 0x08, 0x37, 0x0a));
    t[1] = 0x01; t[3] = 0xff; t[5] = 0x02; req(t, 7); CHECK(nrsp == 1 && is_err(0, 0x08, 1, 0x0a));   /* no includes */
    /* descriptors */
    req(fi, 5); CHECK(nrsp == 1 && rsp_len[0] == 6 && rsp[0][0] == 0x05 && rsp[0][1] == 1 && rsp[0][2] == 0x23 && rsp[0][4] == 0x02 && rsp[0][5] == 0x29);
    fi[1] = 0x34; fi[3] = 0x37; req(fi, 5);
    CHECK(nrsp == 1 && rsp_len[0] == 20 && rsp[0][1] == 2 && rsp[0][2] == 0x34 && !memcmp(rsp[0] + 4, oracle_eu, 16));
    fi[1] = 0x35; req(fi, 5);
    CHECK(nrsp == 1 && rsp_len[0] == 10 && rsp[0][1] == 1 && rsp[0][2] == 0x35 && rsp[0][6] == 0x36 && rsp[0][8] == 0x03 && rsp[0][9] == 0x28);
    fi[1] = 0x38; fi[3] = 0xff; req(fi, 5); CHECK(nrsp == 1 && is_err(0, 0x04, 0x38, 0x0a));
    /* find the AMS service by its UUID */
    memcpy(fv + 7, oracle_ams, 16); req(fv, 23);
    CHECK(nrsp == 1 && rsp_len[0] == 5 && rsp[0][0] == 0x07 && rsp[0][1] == 0x2f && rsp[0][3] == 0x37);
    fv[7] ^= 1; req(fv, 23); CHECK(nrsp == 1 && is_err(0, 0x06, 1, 0x0a));
    fv[7] = 0x01; fv[8] = 0x18; req(fv, 9);   /* the GATT service by its 16-bit UUID */
    CHECK(nrsp == 1 && rsp_len[0] == 5 && rsp[0][1] == 0x01 && rsp[0][3] == 0x04);
    { uint8_t t2[7] = { 0x08, 0x01, 0x00, 0x04, 0x00, 0x03, 0x28 }; req(t2, 7);   /* Service Changed: indicate, value 0x0003, UUID 2A05 */
      CHECK(nrsp == 1 && rsp_len[0] == 9 && rsp[0][1] == 7 && rsp[0][2] == 0x02 && rsp[0][4] == 0x20 && rsp[0][5] == 0x03 && rsp[0][7] == 0x05 && rsp[0][8] == 0x2a); }
    { uint8_t f2[5] = { 0x04, 0x03, 0x00, 0x04, 0x00 }; req(f2, 5);
      CHECK(nrsp == 1 && rsp_len[0] == 10 && rsp[0][1] == 1 && rsp[0][2] == 0x03 && rsp[0][4] == 0x05 && rsp[0][5] == 0x2a && rsp[0][6] == 0x04 && rsp[0][8] == 0x02); }
    { uint8_t w2[5] = { 0x12, 0x04, 0x00, 2, 0 }; req(w2, 5); CHECK(nrsp == 1 && rsp[0][0] == 0x13 && ams.cccd_sc == 2); }
    /* reads of declarations and of a value that cannot be read */
    { uint8_t r1[3] = { 0x0a, 0x2f, 0x00 }; req(r1, 3); CHECK(nrsp == 1 && rsp_len[0] == 17 && rsp[0][0] == 0x0b && !memcmp(rsp[0] + 1, oracle_ams, 16)); }
    { uint8_t r1[3] = { 0x0a, 0x31, 0x00 }; req(r1, 3); CHECK(nrsp == 1 && is_err(0, 0x0a, 0x31, 0x02)); }
    { uint8_t r1[3] = { 0x0a, 0x99, 0x00 }; req(r1, 3); CHECK(nrsp == 1 && is_err(0, 0x0a, 0x99, 0x01)); }
    { uint8_t r1[5] = { 0x0c, 0x2f, 0x00, 17, 0 }; req(r1, 5); CHECK(nrsp == 1 && is_err(0, 0x0c, 0x2f, 0x07)); }
    { uint8_t r1[5] = { 0x0e, 0x31, 0x00, 0x34, 0 }; req(r1, 5); CHECK(nrsp == 1 && is_err(0, 0x0e, 0x31, 0x06)); }
    { uint8_t r1[5] = { 0x16, 0x2f, 0x00, 0, 0 }; req(r1, 5); CHECK(nrsp == 1 && is_err(0, 0x16, 0x2f, 0x03)); }
    /* ANCS left out */
    setenv("OURS_AIR_AMS_ANCS", "0", 1); ams_start(NULL); unsetenv("OURS_AIR_AMS_ANCS");
    g[1] = 1; g[5] = 0x00; req(g, 7);
    CHECK(nrsp == 1 && rsp[0][2] == 0x01 && rsp[0][1] == 6);
    g[1] = 5; req(g, 7);
    CHECK(nrsp == 1 && rsp[0][2] == 0x2f && !memcmp(rsp[0] + 6, oracle_ams, 16));
    { uint8_t w[5] = { 0x12, 0x23, 0x00, 1, 0 }; req(w, 5); CHECK(nrsp == 1 && is_err(0, 0x12, 0x23, 0x01)); }
}

static void ams_flow(void)
{
    static const uint8_t on[2] = { 1, 0 }, trk[5] = { 2, 0, 1, 2, 3 }, ply[2] = { 0, 1 };
    uint8_t c;
    ams_start(NULL);
    shim_clock_ns = 40000000000ll;   /* 40 s: the track has played 40 s */
    wr(0x34, trk, 5); CHECK(nrsp == 1 && is_err(0, 0x12, 0x34, 0xa0));   /* before the subscription */
    { uint8_t ea[2] = { 2, 2 }; wr(0x37, ea, 2); CHECK(nrsp == 1 && is_err(0, 0x12, 0x37, 0xa0)); }
    wr(0x35, on, 2); CHECK(nrsp == 1 && rsp_len[0] == 1 && rsp[0][0] == 0x13 && ams.cccd_eu == 1);
    wr(0x35, on, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x35, 0x0d));
    wr(0x34, trk, 5);   /* the response first, then the four initial values in the order written */
    CHECK(nrsp == 5 && rsp[0][0] == 0x13);
    CHECK(is_eu(1, 2, 0, 0, "Ours Band") && is_eu(2, 2, 1, 0, "Test Album") && is_eu(3, 2, 2, 0, "Emu Song One") && is_eu(4, 2, 3, 0, "215.000"));
    wr(0x34, ply, 2);   /* a player write: entity 0, attribute 1 (PlaybackInfo) only */
    CHECK(nrsp == 2 && rsp[0][0] == 0x13 && is_eu(1, 0, 1, 0, "1,1.0,40.000"));
    { uint8_t bad[2] = { 3, 0 }; wr(0x34, bad, 2); CHECK(nrsp == 1 && is_err(0, 0x12, 0x34, 0xa1)); }
    { uint8_t bad[3] = { 2, 0, 4 }; wr(0x34, bad, 3); CHECK(nrsp == 1 && is_err(0, 0x12, 0x34, 0xa1)); }
    { uint8_t bad[1] = { 2 }; wr(0x34, bad, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x34, 0xa1)); }
    CHECK(ams.reg[2] == 0xf && ams.reg[0] == 0x2);   /* a refused write leaves the registration */
    /* Remote Command: pause, then next */
    shim_clock_ns = 41500000000ll;
    c = 1; wr(0x31, &c, 1);
    CHECK(nrsp == 2 && rsp[0][0] == 0x13 && is_eu(1, 0, 1, 0, "0,0.0,41.500") && !ams.playing);
    c = 1; wr(0x31, &c, 1); CHECK(nrsp == 1 && rsp[0][0] == 0x13);   /* already paused: accepted, nothing changes */
    shim_clock_ns = 50000000000ll;
    c = 0; wr(0x31, &c, 1); CHECK(nrsp == 2 && is_eu(1, 0, 1, 0, "1,1.0,41.500") && ams.playing);
    shim_clock_ns = 52000000000ll;
    c = 3; wr(0x31, &c, 1);
    CHECK(nrsp == 6 && rsp[0][0] == 0x13 && is_eu(1, 2, 0, 0, "Ours Band") && is_eu(3, 2, 2, 0, "Second Tune") && is_eu(4, 2, 3, 0, "187.500") &&
          is_eu(5, 0, 1, 0, "1,1.0,0.000") && ams.cur == 1);
    c = 2; wr(0x31, &c, 1); CHECK(nrsp == 2 && is_eu(1, 0, 1, 0, "0,0.0,0.000"));
    c = 4; wr(0x31, &c, 1);   /* within 3 s: back to the first track */
    CHECK(nrsp == 6 && is_eu(3, 2, 2, 0, "Emu Song One") && ams.cur == 0);
    /* failure paths */
    c = 0x41; wr(0x31, &c, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x31, 0xa1));
    { uint8_t two[2] = { 0, 0 }; wr(0x31, two, 2); CHECK(nrsp == 1 && is_err(0, 0x12, 0x31, 0xa1)); }
    ams.rc_err[2] = 0x0e; c = 2; wr(0x31, &c, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x31, 0x0e)); ams.rc_err[2] = 0;
    { bool was = ams.playing; unsigned cur = ams.cur;
      ams.rc_n = 2; c = 3; wr(0x31, &c, 1); CHECK(nrsp == 1 && rsp[0][0] == 0x13 && ams.cur == cur && ams.playing == was); }   /* not listed: accepted, ignored */
    { uint8_t r52[4] = { 0x52, 0x31, 0x00, 0x00 }; req(r52, 4); CHECK(nrsp == 1 && is_eu(0, 0, 1, 0, "1,1.0,0.000")); }   /* Write Command: no response */
    /* the supported list on subscribe */
    ams.rc_n = 3; ams.rc_list[0] = 0; ams.rc_list[1] = 1; ams.rc_list[2] = 2;
    wr(0x32, on, 2); CHECK(nrsp == 2 && rsp[0][0] == 0x13 && rsp_len[1] == 6 && rsp[1][0] == 0x1b && rsp[1][1] == 0x31 && rsp[1][3] == 0 && rsp[1][5] == 2);
    /* a long title: cut to 17 bytes with the truncated flag, whole through Entity Attribute (read, then read blob) */
    { uint8_t ea[2] = { 2, 2 }, rd[3] = { 0x0a, 0x37, 0 }, rb[5] = { 0x0c, 0x37, 0, 22, 0 };
      req(rd, 3); CHECK(nrsp == 1 && is_err(0, 0x0a, 0x37, 0xa2));
      ams.cur = 3; ams_changed(D_TRACK);
      collect(); CHECK(nrsp == 4 && is_eu(2, 2, 2, 1, "A Very Long Song ") && rsp_len[2] == 23);
      wr(0x37, ea, 2); CHECK(nrsp == 1 && rsp[0][0] == 0x13);
      req(rd, 3); CHECK(nrsp == 1 && rsp_len[0] == 23 && rsp[0][0] == 0x0b && !memcmp(rsp[0] + 1, "A Very Long Song Title", 22));
      req(rb, 5); CHECK(nrsp == 1 && rsp[0][0] == 0x0d && rsp_len[0] == 1 + 15 && !memcmp(rsp[0] + 1, " For Truncation", 15)); }
    /* a UTF-8 character is never cut in two */
    snprintf(ams.tr[3].title, AMS_TXT, "%s", "1234567890123456\xc3\xa9tail");
    ams_changed(1u << 10); collect();
    CHECK(nrsp == 1 && is_eu(0, 2, 2, 1, "1234567890123456"));
    /* unsubscribing Entity Update drops the registrations */
    { uint8_t off[2] = { 0, 0 }; wr(0x35, off, 2); CHECK(ams.reg[0] == 0 && ams.reg[2] == 0); c = 3; ams.rc_n = 5; ams.rc_list[3] = 3; wr(0x31, &c, 1); CHECK(nrsp == 1); }
}

static void ams_ancs(void)
{
    static const uint8_t on[2] = { 1, 0 };
    uint8_t ga[32] = { 1 }, back[64]; unsigned bn = 0;
    const char *id = "com.example.app";
    ams_start(NULL);
    wr(0x23, on, 2); CHECK(nrsp == 1 && rsp[0][0] == 0x13 && ams.cccd_ns == 1);
    memcpy(ga + 1, id, strlen(id) + 1); ga[2 + strlen(id)] = 0;
    wr(0x25, ga, 2 + (unsigned)strlen(id) + 1);   /* Data Source not subscribed: accepted, no notification */
    CHECK(nrsp == 1 && rsp[0][0] == 0x13);
    wr(0x28, on, 2); CHECK(nrsp == 1 && rsp[0][0] == 0x13);
    wr(0x25, ga, 2 + (unsigned)strlen(id) + 1);
    CHECK(nrsp >= 2 && rsp[0][0] == 0x13);
    for (unsigned i = 1; i < nrsp; i++) { CHECK(rsp[i][0] == 0x1b && rsp[i][1] == 0x27 && rsp_len[i] <= 23); memcpy(back + bn, rsp[i] + 3, rsp_len[i] - 3); bn += rsp_len[i] - 3; }
    CHECK(bn == 1 + strlen(id) + 1 + 3 && back[0] == 1 && !memcmp(back + 1, id, strlen(id) + 1) && back[bn - 3] == 0 && back[bn - 2] == 0 && back[bn - 1] == 0);
    { uint8_t g0[8] = { 0, 1, 2, 3, 4, 1 }; wr(0x25, g0, 6); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa2)); }
    { uint8_t g0[3] = { 0, 1, 2 }; wr(0x25, g0, 3); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa1)); }
    { uint8_t g2[6] = { 2, 1, 2, 3, 4, 0 }; wr(0x25, g2, 6); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa2)); }
    { uint8_t g9[1] = { 9 }; wr(0x25, g9, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa0)); }
    { uint8_t g1[3] = { 1, 'x', 'y' }; wr(0x25, g1, 3); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa1)); }
    { uint8_t x[1] = { 0 }; wr(0x22, x, 1); CHECK(nrsp == 1 && is_err(0, 0x12, 0x22, 0x03)); }
    /* a long Get App Attributes through Prepare Write + Execute Write, as a client sends a command longer than MTU-3 */
    { const char *lid = "com.example.calendar"; uint8_t cmd[64], pw[32], ex[2] = { 0x18, 0x01 }; unsigned cl = 0, off;
      cmd[cl++] = 1; memcpy(cmd + cl, lid, strlen(lid) + 1); cl += (unsigned)strlen(lid) + 1; cmd[cl++] = 0;
      for (off = 0; off < cl; off += 18) {
          unsigned k = cl - off > 18 ? 18 : cl - off;
          pw[0] = 0x16; pw[1] = 0x25; pw[2] = 0; pw[3] = off & 0xff; pw[4] = off >> 8; memcpy(pw + 5, cmd + off, k);
          req(pw, 5 + k); CHECK(nrsp == 1 && rsp[0][0] == 0x17 && rsp_len[0] == 5 + k && !memcmp(rsp[0] + 1, pw + 1, 4 + k));
      }
      req(ex, 2);
      CHECK(nrsp >= 2 && rsp[0][0] == 0x19 && rsp[1][0] == 0x1b && rsp[1][1] == 0x27 && rsp[1][3] == 1 && !memcmp(rsp[1] + 4, "com.example.calend", 18));
      /* out of order, then cancel, then a different handle in one queue */
      pw[3] = 5; req(pw, 6); CHECK(nrsp == 1 && rsp[0][0] == 0x17);
      req(ex, 2); CHECK(nrsp == 1 && is_err(0, 0x18, 0x25, 0x07));
      pw[3] = 0; req(pw, 6); ex[1] = 0; req(ex, 2); CHECK(nrsp == 1 && rsp[0][0] == 0x19 && ams.pwn == 0);
      req(pw, 6); pw[1] = 0x31; req(pw, 6); CHECK(nrsp == 1 && is_err(0, 0x16, 0x31, 0x09));
      ex[1] = 2; req(ex, 2); CHECK(nrsp == 1 && is_err(0, 0x18, 0x25, 0x04) && ams.pwn == 0); }
}

static bool is_ns(unsigned i, unsigned id, unsigned flags, uint32_t uid)
{
    return i < nrsp && rsp_len[i] == 11 && rsp[i][0] == 0x1b && rsp[i][1] == 0x22 && rsp[i][3] == id && rsp[i][4] == flags && rsp[i][5] == 4 &&
           (rsp[i][7] | rsp[i][8] << 8 | rsp[i][9] << 16 | (uint32_t)rsp[i][10] << 24) == uid;
}
static unsigned ds_join(uint8_t *o) { unsigned n = 0; for (unsigned i = 0; i < nrsp; i++) { if (rsp[i][0] == 0x1b && rsp[i][1] == 0x27) { memcpy(o + n, rsp[i] + 3, rsp_len[i] - 3); n += rsp_len[i] - 3; } } return n; }
/* the phone's notifications: events with chosen numbers, numbers used again, answers at once, late, never, cut, refused */
static void ams_notes(void)
{
    const uint8_t on[2] = { 1, 0 }, off[2] = { 0, 0 };
    uint8_t ask[14] = { 0, 0xd2, 0x10, 0, 0, 5, 0, 3, 4, 0, 1, 64, 0, 6 }, b[256]; unsigned n;   /* UID 4306: date, app, message (4 bytes at most), title, positive label */
    ams_start("1000:add:4306,2000:mod:4306,3000:rem:4306,3500:rem:4000000000,4000:add:4306,5000:ans:late/700,6000:ans:never,7000:ans:half,8000:ans:err,9000:ans:ok");
    CHECK(ams.nev == 10);
    shim_clock_ns = 1000000000ll; ams_tick(shim_clock_ns); collect(); CHECK(nrsp == 0 && ams.nt_n == 1);          /* not subscribed: nothing goes out */
    wr(0x28, on, 2); wr(0x23, on, 2); CHECK(nrsp == 2 && rsp[0][0] == 0x13 && is_ns(1, 0, 4, 4306));              /* a session starts with the live ones, marked as pre-existing */
    shim_clock_ns = 2000000000ll; ams_tick(shim_clock_ns); collect(); CHECK(nrsp == 1 && is_ns(0, 1, 0, 4306));
    wr(0x25, ask, 14); CHECK(nrsp >= 2 && rsp[0][0] == 0x13); n = ds_join(b);
    CHECK(n == 5 + 3 + 15 + 3 + 16 + 3 + 4 + 3 + 15 + 3 && !memcmp(b, ask, 5) && b[5] == 5 && b[6] == 15 && b[23] == 0 && b[24] == 16 && !memcmp(b + 26, "com.example.chat", 16) &&
          b[42] == 3 && b[43] == 4 && !memcmp(b + 45, "Shor", 4) && b[49] == 1 && !memcmp(b + 52, "Phone note 4306", 15) && b[67] == 6 && b[68] == 0);
    shim_clock_ns = 3500000000ll; ams_tick(shim_clock_ns); collect(); CHECK(nrsp == 2 && is_ns(0, 2, 0, 4306) && is_ns(1, 2, 0, 4000000000u) && ams.nt_n == 0);
    wr(0x25, ask, 14); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa2));
    shim_clock_ns = 4000000000ll; ams_tick(shim_clock_ns); collect(); CHECK(nrsp == 1 && is_ns(0, 0, 0, 4306) && ams.nt_n == 1);   /* the number is used again */
    shim_clock_ns = 5000000000ll; ams_tick(shim_clock_ns); wr(0x25, ask, 14); CHECK(nrsp == 1 && rsp[0][0] == 0x13);
    ams_tick(5699000000ll); collect(); CHECK(nrsp == 0); ams_tick(5700000000ll); collect(); CHECK(ds_join(b) == n); ams_tick(5800000000ll); collect(); CHECK(nrsp == 0);
    shim_clock_ns = 6000000000ll; ams_tick(shim_clock_ns); wr(0x25, ask, 14); CHECK(nrsp == 1 && rsp[0][0] == 0x13); ams_tick(6900000000ll); collect(); CHECK(nrsp == 0);
    shim_clock_ns = 7000000000ll; ams_tick(shim_clock_ns); wr(0x25, ask, 14); CHECK(nrsp == 2 && rsp_len[1] == 23 && ds_join(b) == 20);
    shim_clock_ns = 8000000000ll; ams_tick(shim_clock_ns); wr(0x25, ask, 14); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa2));
    shim_clock_ns = 9000000000ll; ams_tick(shim_clock_ns); wr(0x25, ask, 14); CHECK(ds_join(b) == n);
    { uint8_t u[6] = { 0, 0xd2, 0x10, 0, 0, 9 }; wr(0x25, u, 6); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa2)); u[5] = 1; wr(0x25, u, 6); CHECK(nrsp == 1 && is_err(0, 0x12, 0x25, 0xa1)); }
    wr(0x23, off, 2); wr(0x23, on, 2); CHECK(nrsp == 2 && is_ns(1, 0, 4, 4306));                                  /* unsubscribe and subscribe on the live link */
    ams.ans_mode = ANS_LATE; ams.ans_ms = 700; wr(0x25, ask, 14); gc_reset(); CHECK(ams.late_n == 0 && ams.nt_n == 1);   /* a new link: the waiting answer is gone, the notifications stay */
    ams_start("1:add:1,2:add:2,3:add:3,4:add:4,5:add:5,6:add:6,7:add:7,8:add:8,9:add:9,10:add:10,11:add:11,12:add:12,13:add:13,14:add:14,15:add:15,16:add:16,17:add:17");
    shim_clock_ns = 1000000000ll; ams_tick(shim_clock_ns); collect(); CHECK(ams.nt_n == ANT_N);
    { static const char *const bad_s[] = { "1:add", "1:add:", "1:add:x", "1:rem:4294967296", "1:rem:-1", "1:mod:1x", "1:ans:soon", "1:ans:late/", "1:ans:late/0", "1:ans:late/5x", "1:ans:late/600001" };
      for (unsigned i = 0; i < G_N_ELEMENTS(bad_s); i++) { const char *bad = ""; setenv("OURS_AIR_AMS_SCRIPT", bad_s[i], 1); CHECK(!ams_init(&bad) && !strcmp(bad, "OURS_AIR_AMS_SCRIPT")); } unsetenv("OURS_AIR_AMS_SCRIPT"); }
}

static void ams_script(void)
{
    static const uint8_t on[2] = { 1, 0 }, trk[3] = { 2, 2, 3 }, ply[3] = { 0, 0, 1 };
    ams_start("1000:pause,2000:next,3000:app:Radio,4000:rclist:0/1,5000:track:2,6000:title:New Name,7000:play");
    CHECK(ams.nev == 7);
    wr(0x35, on, 2); wr(0x34, trk, 3); wr(0x34, ply, 3); wr(0x32, on, 2);
    shim_clock_ns = 1000000000ll; ams_tick(shim_clock_ns); collect();
    CHECK(nrsp == 1 && eu_prefix(0, 0, 1, "0,0.0,1.0"));
    shim_clock_ns = 2500000000ll; ams_tick(shim_clock_ns); collect();
    CHECK(nrsp == 3 && is_eu(0, 2, 2, 0, "Second Tune") && is_eu(1, 2, 3, 0, "187.500") && is_eu(2, 0, 1, 0, "0,0.0,0.000"));
    shim_clock_ns = 4000000000ll; ams_tick(shim_clock_ns); collect();   /* two events due: the app change and the new list */
    CHECK(nrsp == 4 && is_eu(0, 0, 0, 0, "Radio") && rsp[2][1] == 0x31 && rsp_len[2] == 3 + 5 && rsp_len[3] == 3 + 2);
    shim_clock_ns = 7000000000ll; ams_tick(shim_clock_ns); collect();
    CHECK(nrsp == 5 && is_eu(0, 2, 2, 0, "Caf\xc3\xa9 Lune") && is_eu(1, 2, 3, 0, "242.000") && eu_prefix(2, 0, 1, "0,0.0,0.000") &&
          is_eu(3, 2, 2, 0, "New Name") && is_eu(4, 0, 1, 0, "1,1.0,0.000"));
    CHECK(ams.next_ev == 7);
    /* the phone's values stay across a reconnect; the subscriptions do not */
    gc_reset(); CHECK(ams.cccd_eu == 0 && ams.reg[2] == 0 && !strcmp(ams.tr[ams.cur].title, "New Name") && !strcmp(ams.app, "Radio"));
}

static void ams_parse_bad(void)
{
    static const char *const scripts[] = { "x:pause", "1000pause", "1000:jump", "1000:pause:3", "2000:next,1000:prev", "1000:track:9",
                                           "1000:track", "1000:rclist:1//2", "1000:rclist:300", "1000:app:" };
    static const char *const tracks[] = { "a|b|c", "a|b|c|0", "a|b|c|x", "a|b|c|1|e", "a||c|5", ";" };
    static const char *const lists[] = { "1,", ",1", "256", "1;2", "a" };
    for (unsigned i = 0; i < G_N_ELEMENTS(scripts); i++) {
        const char *bad = "";
        setenv("OURS_AIR_AMS_SCRIPT", scripts[i], 1);
        CHECK(!ams_init(&bad) && !strcmp(bad, "OURS_AIR_AMS_SCRIPT"));
    }
    unsetenv("OURS_AIR_AMS_SCRIPT");
    for (unsigned i = 0; i < G_N_ELEMENTS(tracks); i++) {
        const char *bad = "";
        setenv("OURS_AIR_AMS_TRACKS", tracks[i], 1);
        CHECK(!ams_init(&bad) && !strcmp(bad, "OURS_AIR_AMS_TRACKS"));
    }
    unsetenv("OURS_AIR_AMS_TRACKS");
    for (unsigned i = 0; i < G_N_ELEMENTS(lists); i++) {
        const char *bad = "";
        setenv("OURS_AIR_AMS_RC_LIST", lists[i], 1);
        CHECK(!ams_init(&bad) && !strcmp(bad, "OURS_AIR_AMS_RC_LIST"));
    }
    unsetenv("OURS_AIR_AMS_RC_LIST");
    { const char *bad = ""; setenv("OURS_AIR_AMS_RC_ERR", "3:zz", 1); CHECK(!ams_init(&bad)); setenv("OURS_AIR_AMS_RC_ERR", "3:a1,4:0e", 1);
      CHECK(ams_init(&bad) && ams.rc_err[3] == 0xa1 && ams.rc_err[4] == 0x0e); unsetenv("OURS_AIR_AMS_RC_ERR"); }
    { const char *bad = ""; setenv("OURS_AIR_AMS_ANCS", "2", 1); CHECK(!ams_init(&bad)); unsetenv("OURS_AIR_AMS_ANCS"); }
    { const char *bad = ""; setenv("OURS_AIR_AMS_TRACKS", "T|A|B|1.5", 1); CHECK(ams_init(&bad) && ams.ntr == 1 && ams.tr[0].dur_ms == 1500); unsetenv("OURS_AIR_AMS_TRACKS"); }
}

/* hostile requests and a hostile saved state with the switch on: exact-size buffers, ASan watches every access */
static void ams_hostile(unsigned rounds)
{
    static const uint8_t ops[] = { 0x02, 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x16, 0x18, 0x20, 0x52, 0x1e, 0xd2 };
    ams_start("500:add:7,700:ans:late/300,1000:pause,1500:rem:7,1600:add:9,2000:next");
    for (unsigned r = 0; r < rounds; r++) {
        unsigned n = 1 + rnd() % 30;
        uint8_t *p = exact(4 + n);
        p[0] = n; p[1] = 0; p[2] = 4; p[3] = 0;
        p[4] = ops[rnd() % G_N_ELEMENTS(ops)];
        if (n >= 3 && (rnd() & 1)) { p[5] = rnd() % 0x3a; p[6] = (rnd() % 8) ? 0 : rnd(); }
        if (rnd() % 7 == 0) { ams.cccd_eu = rnd(); ams.cccd_ds = rnd(); ams.cccd_rc = rnd(); }
        if (rnd() % 50 == 0) { fresh(0x10000); }
        central_att(p, 4 + n);
        if (rnd() & 1) { ams_tick(rnd() % 3000000000ll); }
        if (rnd() % 3 == 0) { collect(); }
        free(p);
    }
    for (unsigned k = 0; k < 2000; k++) {   /* a damaged saved state, then normal work on it */
        uint8_t *b = (uint8_t *)&ams;
        for (unsigned i = 0; i < 64; i++) { b[rnd() % sizeof(ams)] = rnd(); }
        ams.inited = true;
        air_clamp_loaded_state();
        CHECK(ams.sqn <= AMS_SQ && ams.cur < ams.ntr && ams.next_ev <= ams.nev && ams.rc_n <= AMS_RCN);
        { uint8_t rd[3] = { 0x0a, 0x37, 0 }, w[4] = { 0x12, 0x31, 0, 3 }, g[7] = { 0x10, 1, 0, 0xff, 0xff, 0, 0x28 };
          req(rd, 3); req(w, 4); req(g, 7); ams_changed(0xffff); ams_tick(rnd()); collect(); }
    }
    /* the server queue fills: PDUs are dropped and counted, never written past the end */
    ams_start(NULL);
    { uint8_t on[2] = { 1, 0 }, trk[5] = { 2, 0, 1, 2, 3 }; wr(0x35, on, 2); wr(0x34, trk, 5);
      for (unsigned i = 0; i < 20; i++) { ams_changed(D_TRACK); }
      CHECK(ams.sqn == AMS_SQ && ams.sq_dropped > 0); collect(); }
    unsetenv("OURS_AIR_AMS"); ams_st = 0;
}

/* H110, H115, H116: the link knobs. DLE answer, fragmentation of our ATT PDUs, reassembly of the glasses' fragmented PDUs,
 * and a queued PDU that stays queued while the RX ring slot is full. */
static void link_knobs(void)
{
    const uint32_t S = 0x10000, CS = CS_BASE + 3 * CS_STRIDE;
    static const uint8_t lreq[9] = { 0x14, 251, 0, 0x90, 0x42, 251, 0, 0x90, 0x42 };
    uint8_t att[247], pl[64];
    unsigned txn;

    /* without OURS_AIR_DLE: 27-octet fragments, LLID 2 then 1 */
    unsetenv("OURS_AIR_DLE");
    fresh(S); ring_bufs(); put_conn(0, CS);
    put_pdu(D_BASE + D_STRIDE * 3, 0x3000, 3 | (9 << 8), lreq, 9);
    CHECK(event());
    CHECK(!cn.dle && cn.qn == 0 && em[0x4000] == 0x15 && em[0x4001] == 27);   /* answered in the same event: ring slot 0 */
    cn.qn = 0; cn.att_mtu = 247;
    memset(att, 0x5a, sizeof(att)); att[0] = 0x52;
    att_send(att, 100);
    CHECK(cn.qn == 4 && cn.q[0].llid == 2 && cn.q[0].len == 27 && cn.q[1].llid == 1 && cn.q[3].len == 104 - 81);
    CHECK(cn.q[0].data[0] == 100 && cn.q[0].data[1] == 0 && cn.q[0].data[2] == 4 && cn.q[0].data[4] == 0x52);
    cn.qn = 0;
    att_send(att, 248);   /* above the ATT MTU: refused */
    CHECK(cn.qn == 0);

    /* with OURS_AIR_DLE: the answer carries 251, our PDUs then carry up to 247 (payload + MIC <= 251) */
    setenv("OURS_AIR_DLE", "1", 1);
    fresh(S); ring_bufs(); put_conn(0, CS);
    put_pdu(D_BASE + D_STRIDE * 3, 0x3000, 3 | (9 << 8), lreq, 9);
    CHECK(event());
    CHECK(cn.dle && cn.peer_maxrx == 251 && air_llmax() == 247);
    CHECK(cn.qn == 0);   /* the answer went out in the same event */
    CHECK(em[0x4000] == 0x15 && em[0x4001] == 251 && em[0x4005] == 251);
    cn.att_mtu = 247;
    att_send(att, 244);   /* 4 + 244 = 248 > 247: two PDUs */
    CHECK(cn.qn == 2 && cn.q[0].len == 247 && cn.q[0].llid == 2 && cn.q[1].len == 1 && cn.q[1].llid == 1);
    cn.qn = 0;
    att_send(att, 243);   /* 4 + 243 = 247: one PDU */
    CHECK(cn.qn == 1 && cn.q[0].len == 247);
    /* the ring slot is still full from the first event: the PDU must stay queued, then leave once the slot is free */
    txn = cn.txn;
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(cn.qn == 1);
    w16(RING_OFF, 0);
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(cn.qn == 0 && em[0x4000] == 243 && em[0x4004] == 0x52);

    /* reassembly: a notification of 40 value bytes in a start PDU of 27 and a continuation of 20 */
    fresh(S); ring_bufs(); put_conn(0, CS);
    app.enabled = true; gc.h_notify = 0x10; app.rxlen = 0;
    memset(pl, 0, sizeof(pl));
    pl[0] = 43; pl[1] = 0; pl[2] = 4; pl[3] = 0; pl[4] = 0x1b; pl[5] = 0x10; pl[6] = 0;
    pl[7] = 0xaa; pl[8] = 0x55; pl[9] = 0x01; pl[10] = 0x00;   /* an AA55 frame start that announces more than arrives */
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * cn.txn, 0x3000, 2 | (27 << 8), pl, 27);
    CHECK(event());
    CHECK(cn.l2n == 27 && app.rxlen == 0);
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * cn.txn, 0x3100, 1 | (20 << 8), pl + 27, 20);
    w16(RING_OFF, 0);
    CHECK(event());
    CHECK(cn.l2n == 0 && app.rxlen == 40);
    /* a continuation that overruns the announced length is dropped */
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * cn.txn, 0x3000, 2 | (27 << 8), pl, 27);
    w16(RING_OFF, 0);
    CHECK(event());
    put_pdu(D_BASE + D_STRIDE * 3 + 0x10 * cn.txn, 0x3100, 1 | (30 << 8), pl + 27, 30);
    w16(RING_OFF, 0);
    app.rxlen = 0;
    CHECK(event());
    CHECK(cn.l2n == 0 && app.rxlen == 0);
    unsetenv("OURS_AIR_DLE");
    app.enabled = false;
}

/* H118: after our STK LL_ENC_REQ the central sends no LL data PDU until the peripheral's LL_START_ENC_RSP (or a reject): queued
 * data and non-procedure LL control PDUs wait, only the procedure's own PDUs and LL_TERMINATE_IND go out, empty PDUs fill the
 * events. Without the pause (OURS_AIR_ENC observation path) the queue keeps its plain order. */
static void enc_pause_one(bool paused, unsigned release_op)
{
    const uint32_t CS = CS_BASE + 3 * CS_STRIDE, D = D_BASE + D_STRIDE * 3;
    static const uint8_t data[11] = { 7, 0, 4, 0, 0x52, 0x10, 0, 1, 2, 3, 4 };
    uint8_t encreq[23] = { 0x03 }, ctl[2] = { 0x07, 0x2a }, rel[2] = { (uint8_t)release_op, 0x03 };

    fresh(0x10000); ring_bufs(); put_conn(0, CS);
    enc.enabled = true; enc.use_stk = true; enc.state = 1; enc.data_paused = paused;
    central_queue(3, encreq, 23);
    central_queue(2, data, 11);
    /* event 1: the LL_ENC_REQ */
    put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(em[0x4000] == 0x03 && (rd16(em, RING_OFF + 4) & 3) == 3 && (rd16(em, RING_OFF + 4) >> 8) == 23);
    if (!paused) {   /* plain order: the data PDU goes out next */
        w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
        CHECK(event());
        CHECK((rd16(em, RING_OFF + 4) & 3) == 2 && (rd16(em, RING_OFF + 4) >> 8) == 11 && cn.qn == 0);
        return;
    }
    /* event 2: data held, an empty PDU instead */
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK((rd16(em, RING_OFF + 4) & 3) == 1 && (rd16(em, RING_OFF + 4) >> 8) == 0 && cn.qn == 1 && cn.q[0].llid == 2);
    /* event 3: a non-procedure LL control PDU (LL_UNKNOWN_RSP) is held too (Core 7.0 Vol 6 Part B 5.1.3.1.1) */
    central_queue(3, ctl, 2);
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK((rd16(em, RING_OFF + 4) & 3) == 1 && (rd16(em, RING_OFF + 4) >> 8) == 0 && cn.qn == 2 && cn.q[0].llid == 2 && cn.q[1].data[0] == 0x07);
    /* event 3b: an LL_START_ENC_RSP (a PDU the procedure needs) queued behind both goes out ahead of them */
    { uint8_t ser[1] = { 0x06 }; central_queue(3, ser, 1); }
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(em[0x4000] == 0x06 && (rd16(em, RING_OFF + 4) & 3) == 3 && cn.qn == 2 && cn.q[0].llid == 2 && cn.q[1].data[0] == 0x07);
    /* event 4: the peripheral ends the procedure (LL_START_ENC_RSP in state 4, or a reject); the data leaves in the next event */
    if (release_op == 0x06) { enc.state = 4; enc.keys_ok = false; }
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3100, 3 | ((release_op == 0x06 ? 1 : 2) << 8), rel, release_op == 0x06 ? 1 : 2);
    CHECK(event());
    CHECK(!enc.data_paused);
    if (cn.qn && cn.q[0].llid == 2) {   /* the data was still queued during the release event: it must leave now */
        w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
        CHECK(event());
    }
    CHECK(em[0x4004] == 0x52 && (rd16(em, RING_OFF + 4) & 3) == 2 && (rd16(em, RING_OFF + 4) >> 8) == 11);
    /* the held LL_UNKNOWN_RSP follows the data, in its queue order */
    CHECK(cn.qn >= 1 && cn.q[0].llid == 3 && cn.q[0].data[0] == 0x07);
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(em[0x4000] == 0x07 && (rd16(em, RING_OFF + 4) & 3) == 3);
}

/* the real enc_tick sets the pause: SMP has an STK, GATT is done, the queue is empty, event >= start_event; then a data PDU queued
 * after the LL_ENC_REQ waits (empty PDU on air) and an LL_TERMINATE_IND still goes out */
static void enc_pause_from_tick(void)
{
    const uint32_t CS = CS_BASE + 3 * CS_STRIDE, D = D_BASE + D_STRIDE * 3;
    static const uint8_t data[11] = { 7, 0, 4, 0, 0x52, 0x10, 0, 1, 2, 3, 4 };
    uint8_t term[2] = { 0x02, 0x13 };

    fresh(0x10000); ring_bufs(); put_conn(0, CS);
    CHECK(enc.enabled && smp.enabled && !enc.data_paused);
    gc.state = G_DONE; smp.state = S_DONE; smp.have_stk = true; memset(smp.stk, 0x11, sizeof(smp.stk));
    cn.events = enc.start_event;
    enc_tick();
    CHECK(enc.state == 1 && enc.use_stk && enc.data_paused && cn.qn == 1 && cn.q[0].llid == 3 && cn.q[0].data[0] == 0x03);
    central_queue(2, data, 11);
    put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(em[0x4000] == 0x03 && (rd16(em, RING_OFF + 4) & 3) == 3 && cn.qn == 1 && cn.q[0].llid == 2);
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK((rd16(em, RING_OFF + 4) & 3) == 1 && (rd16(em, RING_OFF + 4) >> 8) == 0 && cn.qn == 1);
    central_queue(3, term, 2);
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(em[0x4000] == 0x02 && (rd16(em, RING_OFF + 4) & 3) == 3 && cn.qn == 1 && cn.q[0].llid == 2);
}
/* H116 with H118: on the encrypted link a central PDU that meets a full RX ring slot stays queued, and the next try uses the SAME
 * c2p counter (same ciphertext and MIC); the counter advances only when the ring took the PDU */
static void enc_retry_same_counter(void)
{
    const uint32_t CS = CS_BASE + 3 * CS_STRIDE, D = D_BASE + D_STRIDE * 3;
    static const uint8_t data[11] = { 7, 0, 4, 0, 0x52, 0x10, 0, 1, 2, 3, 4 };
    uint8_t ct[32];

    fresh(0x10000); ring_bufs(); put_conn(0, CS);
    enc.enabled = true; enc.use_stk = true; enc.state = 7; enc.keys_ok = true; enc.data_paused = false;
    for (unsigned i = 0; i < sizeof(enc.sk); i++) { enc.sk[i] = 0x30 + i; }
    for (unsigned i = 0; i < sizeof(enc.iv); i++) { enc.iv[i] = 0x50 + i; }
    enc.c2p_ctr = 5;
    w16(CS + 2, 2);   /* the firmware's RX decrypt flag on: the model adds the MIC */
    central_queue(2, data, 11);
    w16(RING_OFF, 0x8000);   /* ring slot 0 still full */
    put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(cn.qn == 1 && enc.c2p_ctr == 5);   /* not delivered: still queued, counter unchanged */
    w16(RING_OFF, 0x8000);   /* full again: a second refused try */
    put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    CHECK(cn.qn == 1 && enc.c2p_ctr == 5);
    w16(RING_OFF, 0); put_pdu(D + 0x10 * cn.txn, 0x3000, 1, NULL, 0);
    CHECK(event());
    ours_le_ccm_encrypt(enc.sk, enc.iv, 5, 1, 2, data, 11, ct);
    CHECK(cn.qn == 0 && enc.c2p_ctr == 6 && (rd16(em, RING_OFF + 4) >> 8) == 15 && !memcmp(em + 0x4000, data, 11) && !memcmp(em + 0x4000 + 11, ct + 11, 4));
    enc_reset();
}

static void enc_pause(void)
{
    enc_pause_one(false, 0);
    enc_pause_one(true, 0x06);   /* LL_START_ENC_RSP */
    enc_pause_one(true, 0x0d);   /* LL_REJECT_IND */
    enc_pause_one(true, 0x11);   /* LL_REJECT_EXT_IND of opcode 0x03 */
    enc_reset();
    CHECK(!enc.data_paused);
    enc_pause_from_tick();
    enc_retry_same_counter();
}

int main(void)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/air.log", getenv("AIR_TEST_DIR") ? getenv("AIR_TEST_DIR") : ".");
    setenv("OURS_AIR", "1", 1);
    setenv("OURS_AIR_LOG", path, 1);
    setenv("OURS_AIR_CENTRAL", "0", 1);
    setenv("OURS_AIR_GATT", "1", 1);
    setenv("OURS_AIR_APP", "1", 1);
    setenv("OURS_AIR_SMP", "1", 1);
    setenv("OURS_AIR_ENC", "1", 1);
    CHECK(ours_air_enabled());
    CHECK(air_log != NULL);

    hostile_conn();
    link_knobs();
    enc_pause();
    hostile_adv();
    hostile_handlers(20000);
    hostile_app_stream(20000);
    hostile_events(20000);
    connect_and_snapshot();
    snapshot_hostile();
    ams_off_unchanged();
    ams_discovery();
    ams_flow();
    ams_ancs();
    ams_script();
    ams_notes();
    ams_parse_bad();
    ams_hostile(20000);
    hostile_handlers(5000);   /* again with the switch state left by the AMS tests (off) */
    printf("central bounds: %d failed (%u log calls)\n", fails, shim_log_calls);
    free(em);
    return fails != 0;
}
