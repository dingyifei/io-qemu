/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of hw/arm/ours_btc_air.c (the virtual central) against hostile exchange memory and hostile peripheral PDUs.
 * The exchange memory is what the guest firmware writes, so every offset, length and index read from it is guest-controlled.
 * The test builds the file in one translation unit with small stand-ins for the QEMU headers (tests/ours/shim) and ASan + UBSan,
 * and uses buffers of exactly the size the model is told, so an access one byte past the end is an ASan report.
 * Synthetic values only; no firmware bytes. Build and run: tests/ours/run-air-test.sh  (exit 0 = pass). */
#include <limits.h>
#include "air_under_test.c"

unsigned shim_log_calls;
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
    hostile_adv();
    hostile_handlers(20000);
    hostile_app_stream(20000);
    hostile_events(20000);
    connect_and_snapshot();
    snapshot_hostile();
    printf("central bounds: %d failed (%u log calls)\n", fails, shim_log_calls);
    free(em);
    return fails != 0;
}
