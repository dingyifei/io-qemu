/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours-btc-air: virtual air bus, B0 = advertising PDUs leave the stock controller.
 *
 * Written from OUR static analysis of the stock controller image: field offsets below are the ones the
 * firmware itself writes in 0x5384c / 0x749f4.  Nothing is taken from third-party models or
 * excluded material; the constants of the vendor's application protocol that this file holds are named in NOTICE 4a.
 * Everything here is a HARNESS ASSUMPTION about the hardware.
 *
 *  ET entry E (16 B at et_off + 0x10*idx): +8 CS pointer (>>3), +2/+4/+6 clock/fine.
 *  CS (EM + (ptr<<3)): +0x00 format (4 legacy, 5 legacy high-duty directed, 6 extended),
 *    +0x08..0x0d AdvA (air order), +0x0e/+0x10 access address, +0x12/+0x14 CRCInit,
 *    +0x24 first TX descriptor pointer (>>3), +0x36 bits 7:5 channel map (bit0 ch37).
 *  TX descriptor D (16 B): +2 header (type 3:0, ChSel 5, TxAdd 6, RxAdd 7, length 15:8),
 *    +4 payload pointer (EM byte offset >> 1).  Legacy advertising PDU payload = AdvA (6 B, taken
 *    from CS+0x08: inferred from length = 6 + data) followed by (length-6) bytes at the pointer.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "ours_btc_air.h"
#include "ours_le_ccm.h"
#include "ours_sha256.h"
#include "s4_snapshot.h"

static FILE *air_log;
static int air_state; /* 0 unknown, 1 on, -1 off */
static unsigned air_pdus, air_skipped;
static uint8_t last_adva[6];
static unsigned last_txadd;
static void gc_reset(void);
static void enc_reset(void);
static void smp_on(const uint8_t *pdu, unsigned n);
static void smp_reset(void);
static void smp_tick(void);
static void app_rx(const uint8_t *d, unsigned n);
static void app_tick(void);
static void app_reset(void);
static bool app_on(void);
static void app_mtu_note(unsigned mtu);
static bool app_authed(void);
static bool app_cb_done(void);
static void enc_note(const char *what, const uint8_t *d, unsigned n, int64_t ns);
static void enc_note_rsp(const uint8_t *pl, unsigned len, int64_t ns);

bool ours_air_enabled(void)
{
    if (!air_state) {
        const char *on = getenv("OURS_AIR"), *path = getenv("OURS_AIR_LOG");

        air_state = (on && *on && *on != '0') ? 1 : -1;
        if (air_state > 0 && path && *path) {
            air_log = fopen(path, "w");
            if (air_log) {
                setvbuf(air_log, NULL, _IOLBF, 0);
                fprintf(air_log, "# ours-air log (virtual air bus, advertising only)\n"
                        "# seq\tvirtual_ns\tET_idx\tchannel\taccess_addr\tcrc_init\ttype\ttxadd\trxadd\tlen\tpayload_hex(AdvA first)\n");
            }
        }
        if (air_state > 0) {
            fprintf(stderr, "ours-air: virtual air bus on (advertising only)\n");
        }
    }
    return air_state > 0;
}

#define RING_OFF 0x1810
#define RING_N 6
#define CS_BASE 0x178
#define CS_STRIDE 0xb0
#define D_BASE 0x18d0
#define D_STRIDE 0x70
/* Connection slots the layout above holds: the CS array (CS_BASE + a * CS_STRIDE) ends where the RX ring starts, so slot a must satisfy
 * CS_BASE + (a + 1) * CS_STRIDE <= RING_OFF, i.e. a < 32 (INF: derived from these layout constants, which are our own static analysis). */
#define CONN_SLOTS ((RING_OFF - CS_BASE) / CS_STRIDE)

typedef struct { uint8_t llid, len, data[40]; } CPdu;

static struct {
    bool active, ended;
    unsigned a, adv_events, central_after, central_conn_adv;
    uint32_t cs;
    int64_t anchor0_ns, interval_ns, supervision_ns;
    unsigned txn;           /* next TX descriptor (0/1) the peripheral sends from */
    unsigned c_sn, c_nesn;  /* the central's own SN/NESN */
    uint32_t events;
    CPdu q[8];
    unsigned qn;
    unsigned chan_last, hop;
    unsigned kick_notes, attempts;
    int64_t connect_ns, last_ev_ns;
} cn;

static const char *adv_type_name(unsigned t)
{
    static const char *const n[] = { "ADV_IND", "ADV_DIRECT_IND", "ADV_NONCONN_IND", "SCAN_REQ",
                                     "SCAN_RSP", "CONNECT_IND", "ADV_SCAN_IND" };
    return t < G_N_ELEMENTS(n) ? n[t] : "RFU";
}

static uint16_t rd16(const uint8_t *em, uint32_t off)
{
    return lduw_le_p(em + off);
}

bool ours_air_adv_event(const uint8_t *em, size_t em_size, uint32_t et_off, unsigned idx,
                        int64_t virtual_ns, unsigned *pdu_type)
{
    uint32_t e = et_off + 0x10 * idx, cs, d, payptr, aa, crci;
    unsigned fmt, chmap, hdr, type, len, ch;
    uint8_t pdu[2 + 255], *pl;
    char hex[2 * 255 + 1];
    unsigned i;

    if (!ours_air_enabled() || idx > 15 || (uint64_t)e + 0x10 > em_size || e < et_off) {
        return false;
    }
    /* ET mode word bits 2:0 (our static analysis): 2 = BLE activity
     * (written as 2 | prio<<11), 1 = BT-classic activity (CS at EM+0xeaa8.., stride 0x78).
     * Classic page/inquiry-scan windows are not modelled: skipped and logged, never decoded. */
    if ((rd16(em, e) & 7) != 2) {
        if (air_log && air_skipped++ < 40) {
            fprintf(air_log, "# skipped ET[%u] t=%" PRId64 " mode word 0x%04x: not a BLE activity "
                    "(BT-classic window, not modelled)\n", idx, virtual_ns, rd16(em, e));
        }
        return false;
    }
    cs = (uint32_t)rd16(em, e + 8) * 8;
    if ((uint64_t)cs + 0xb0 > em_size) {
        qemu_log_mask(LOG_UNIMP, "ours-air: ET[%u] CS pointer 0x%x out of range, skipped\n", idx, cs);
        return false;
    }
    fmt = rd16(em, cs + 0) & 7;
    if (fmt != 4 && fmt != 5) {
        qemu_log_mask(LOG_UNIMP, "ours-air: ET[%u] CS format %u is not legacy advertising, skipped "
                      "(extended/connection activities are not modelled yet)\n", idx, fmt);
        if (air_log) {
            fprintf(air_log, "# skipped ET[%u] t=%" PRId64 " CS format %u (not legacy advertising)\n",
                    idx, virtual_ns, fmt);
        }
        return false;
    }
    aa = rd16(em, cs + 0x0e) | ((uint32_t)rd16(em, cs + 0x10) << 16);
    crci = rd16(em, cs + 0x12) | ((uint32_t)rd16(em, cs + 0x14) << 16);
    chmap = (rd16(em, cs + 0x36) >> 5) & 7;
    d = (uint32_t)rd16(em, cs + 0x24) * 8;
    if ((uint64_t)d + 0x10 > em_size) {
        qemu_log_mask(LOG_UNIMP, "ours-air: ET[%u] descriptor 0x%x out of range, skipped\n", idx, d);
        return false;
    }
    hdr = rd16(em, d + 2);
    type = hdr & 0xf;
    if (pdu_type) {
        *pdu_type = type;
    }
    len = (hdr >> 8) & 0xff;
    payptr = (uint32_t)rd16(em, d + 4) * 2;
    if (len < 6 || (uint64_t)payptr + (len - 6) > em_size) {
        qemu_log_mask(LOG_UNIMP, "ours-air: ET[%u] t=%" PRId64 " PDU length %u / payload 0x%x unusable, skipped "
                      "(ET %04x %04x %04x %04x cs=0x%x fmt=%u CS+2=%04x CS+0x24=%04x D=0x%x D words %04x %04x %04x %04x %04x %04x %04x %04x)\n",
                      idx, virtual_ns, len, payptr,
                      rd16(em, e), rd16(em, e + 2), rd16(em, e + 4), rd16(em, e + 6), cs, fmt,
                      rd16(em, cs + 2), rd16(em, cs + 0x24), d,
                      rd16(em, d), rd16(em, d + 2), rd16(em, d + 4), rd16(em, d + 6),
                      rd16(em, d + 8), rd16(em, d + 10), rd16(em, d + 12), rd16(em, d + 14));
        return false;
    }
    pdu[0] = hdr & 0xff;
    pdu[1] = len;
    pl = pdu + 2;
    memcpy(pl, em + cs + 0x08, 6);
    memcpy(last_adva, em + cs + 0x08, 6);
    last_txadd = (hdr >> 6) & 1;
    memcpy(pl + 6, em + payptr, len - 6);
    for (i = 0; i < len; i++) {
        snprintf(hex + 2 * i, 3, "%02x", pl[i]);
    }
    for (ch = 0; ch < 3; ch++) {
        if (!(chmap & (1u << ch))) {
            continue;
        }
        if (air_log) {
            fprintf(air_log, "%u\t%" PRId64 "\t%u\t%u\t0x%08x\t0x%06x\t%s\t%u\t%u\t%u\t%s\n",
                    air_pdus, virtual_ns, idx, 37 + ch, aa, crci, adv_type_name(type),
                    (hdr >> 6) & 1, (hdr >> 7) & 1, len, hex);
        }
        air_pdus++;
    }
    if (air_log && air_pdus <= 3 * 64) {
        /* human decode: AdvA (air order is little-endian; shown MSB first) and the AD structures */
        fprintf(air_log, "# decode ET[%u]: %s AdvA=%02x:%02x:%02x:%02x:%02x:%02x (%s) AD:", idx,
                adv_type_name(type), pl[5], pl[4], pl[3], pl[2], pl[1], pl[0],
                ((hdr >> 6) & 1) ? "random" : "public");
        for (i = 6; i + 1 < len;) {
            unsigned l = pl[i];

            if (!l || i + 1 + l > len) {
                break;
            }
            fprintf(air_log, " [len %u type 0x%02x]", l, pl[i + 1]);
            i += 1 + l;
        }
        fprintf(air_log, "\n");
    }
    return true;
}

/* ===================== B1: virtual central ===================== */

/* synthetic identities: obviously not real (public address 4f:55:52:53:00:01, "OURS" + 0 1) */
static const uint8_t central_addr[6] = { 0x01, 0x00, 0x53, 0x52, 0x55, 0x4f };

static int air_central_st; /* S4: hoisted from a function-local static so a snapshot carries it */
bool ours_air_central_enabled(void)
{
#define st air_central_st
    if (!st) {
        const char *v = getenv("OURS_AIR_CENTRAL");
        st = (v && *v) ? 1 : -1;
        if (st > 0) {
            cn.central_after = (unsigned)strtoul(v, NULL, 10);
            fprintf(stderr, "ours-air: virtual central on (connect after %u adv events)\n",
                    cn.central_after);
        }
    }
    return st > 0 && ours_air_enabled();
#undef st
}

bool ours_air_conn_active(void)
{
    return cn.active;
}

bool ours_air_conn_owns_cs(uint32_t cs)
{
    return cn.active && cs == cn.cs;
}

bool ours_air_central_connect_due(unsigned type, int64_t now_ns)
{
    if (!ours_air_central_enabled() || cn.ended) {
        return false;
    }
    if (cn.active) {
        /* A real central gives up on a link that never produced an event (5 s) or went silent (3 s) and
         * connects again (HARNESS ASSUMPTION: the model's timing is not the hardware's). */
        int64_t ref = cn.events ? cn.last_ev_ns : cn.connect_ns;
        int64_t limit = cn.events ? 3000000000LL : 5000000000LL;

        if (now_ns - ref <= limit) {
            return false;
        }
        if (air_log) {
            fprintf(air_log, "# C> attempt %u failed (%s, %u connection events); connecting again t=%" PRId64 "\n",
                    cn.attempts, cn.events ? "link went silent" : "no connection event", cn.events, now_ns);
        }
        cn.active = false;
        cn.cs = 0;
        cn.adv_events = cn.central_after;
        cn.qn = 0;
    }
    cn.adv_events++;
    return type == 0 && cn.adv_events > cn.central_after; /* ADV_IND = connectable undirected */
}

static void clog(const char *dir, int64_t ns, unsigned ch, const char *what, unsigned hdr, unsigned len,
                 const uint8_t *pl)
{
    unsigned i;
    if (!air_log) {
        return;
    }
    fprintf(air_log, "%u\t%" PRId64 "\t%u\t%u\t-\t-\t%s%s\t0x%02x\t-\t%u\t", air_pdus++, ns, cn.a, ch, dir, what, hdr, len);
    for (i = 0; i < len; i++) {
        fprintf(air_log, "%02x", pl[i]);
    }
    fprintf(air_log, "\n");
}

static bool ring_put(uint8_t *em, size_t sz, unsigned *ridx, unsigned hdr_word, const uint8_t *pl,
                     unsigned len, unsigned rate_ch, uint32_t slot, uint32_t fine)
{
    uint32_t d = RING_OFF + 0x20 * (*ridx % RING_N), bufp;

    if ((uint64_t)d + 0x20 > sz) {
        return false;
    }
    if (rd16(em, d) & 0x8000) {
        qemu_log_mask(LOG_UNIMP, "ours-air: RX ring slot %u still full (firmware has not drained it); central PDU dropped\n", *ridx);
        return false;
    }
    bufp = (uint32_t)rd16(em, d + 0x14) * 2;
    if (!bufp || (uint64_t)bufp + len > sz) {
        qemu_log_mask(LOG_UNIMP, "ours-air: RX ring slot %u has no firmware buffer (+0x14 = 0x%x): STOP, cannot deliver\n",
                      *ridx, bufp);
        return false;
    }
    if (len) {
        memcpy(em + bufp, pl, len);
    }
    stw_le_p(em + d + 2, 0);
    stw_le_p(em + d + 4, hdr_word);
    stw_le_p(em + d + 6, rate_ch);
    stw_le_p(em + d + 8, slot & 0xffff);
    stw_le_p(em + d + 0xa, (slot >> 16) & 0xfff);
    stw_le_p(em + d + 0xc, fine & 0x3ff);
    stw_le_p(em + d + 0x10, 0);
    stw_le_p(em + d, rd16(em, d) | 0x8000); /* full last */
    *ridx = (*ridx + 1) % RING_N;
    return true;
}

bool ours_air_connect(uint8_t *em, size_t sz, unsigned *ridx, int64_t now_ns, uint32_t slot, uint32_t fine)
{
    /* LLData (Core spec Vol 6 Part B 2.3.3.1, inferred): AA, CRCInit, WinSize, WinOffset, Interval, Latency,
     * Timeout, ChM, Hop|SCA.  Values: ours, synthetic. */
    uint8_t p[34];
    const uint32_t aa = 0x50829e1b;   /* an access address chosen by us; it follows the Core spec rules for a data-channel access address */
    const uint32_t crci = 0x4f5253;
    const unsigned winsize = 2, winoff = 1, interval = 24, latency = 0, timeout = 200, hop = 9, sca = 0;

    memcpy(p, central_addr, 6);                     /* InitA */
    memcpy(p + 6, last_adva, 6);                    /* AdvA: the advertiser's address as it was on air */
    stl_le_p(p + 12, aa);
    p[16] = crci & 0xff; p[17] = (crci >> 8) & 0xff; p[18] = (crci >> 16) & 0xff;
    p[19] = winsize;
    stw_le_p(p + 20, winoff);
    stw_le_p(p + 22, interval);
    stw_le_p(p + 24, latency);
    stw_le_p(p + 26, timeout);
    p[28] = 0xff; p[29] = 0xff; p[30] = 0xff; p[31] = 0xff; p[32] = 0x1f;
    p[33] = hop | (sca << 5);
    if (!ring_put(em, sz, ridx, 5 | (34 << 8) /* TxAdd 0, ChSel 0 */, p, 34, 0, slot, fine)) {
        return false;
    }
    cn.active = true;
    cn.attempts++;
    cn.connect_ns = now_ns;
    cn.interval_ns = (int64_t)interval * 1250000;
    cn.supervision_ns = (int64_t)timeout * 10000000;
    cn.anchor0_ns = now_ns + (int64_t)(winoff + 1) * 1250000;
    cn.hop = hop; cn.chan_last = 0; cn.txn = 0; cn.c_sn = 0; cn.c_nesn = 0; cn.events = 0; cn.qn = 0;
    gc_reset();
    cn.cs = 0; /* learnt from the first connection ET entry (format 3, AA match) */
    clog("C>", now_ns, 37, "CONNECT_IND", 5, 34, p);
    if (air_log) {
        fprintf(air_log, "# C> CONNECT_IND InitA=%02x:%02x:%02x:%02x:%02x:%02x AA=0x%08x CRCInit=0x%06x WinSize=%u WinOffset=%u Interval=%u(%.2f ms) Latency=%u Timeout=%u(%u ms) Hop=%u SCA=%u; first anchor t=%" PRId64 " ns\n",
                p[5], p[4], p[3], p[2], p[1], p[0], aa, crci, winsize, winoff, interval, interval * 1.25, latency,
                timeout, timeout * 10, hop, sca, cn.anchor0_ns);
    }
    return true;
}

int64_t ours_air_conn_next_anchor(int64_t kick_ns)
{
    int64_t k = 0;
    if (cn.interval_ns <= 0) {
        return kick_ns;   /* no connection interval known (or a damaged snapshot): nothing to align to, and no division by zero */
    }
    if (kick_ns > cn.anchor0_ns - cn.interval_ns / 2) {
        k = (kick_ns - cn.anchor0_ns + cn.interval_ns / 2) / cn.interval_ns;
    }
    return cn.anchor0_ns + k * cn.interval_ns;
}

static void central_queue(unsigned llid, const uint8_t *d, unsigned len)
{
    if (cn.qn < G_N_ELEMENTS(cn.q)) {
        cn.q[cn.qn].llid = llid;
        cn.q[cn.qn].len = len;
        memcpy(cn.q[cn.qn].data, d, len);
        cn.qn++;
    }
}

enum { S_OFF, S_REQ, S_CONF, S_RAND, S_DONE, S_FAIL };
static struct {
    bool enabled;
    int state;
    unsigned start_event, keysize;
    uint8_t preq[7], pres[7];                 /* air order (first byte = opcode) */
    uint8_t mrand[16], srand[16], sconf[16];  /* MSO first */
    uint8_t stk[16];                          /* MSO first, after key-size truncation */
    bool have_sconf, have_stk, dist, dist_sent, latebond;
} smp;

/* ===================== B2a: start of LE encryption, observation only (env OURS_AIR_ENC=1) =====================
 * HARNESS ASSUMPTION: our central, with SYNTHETIC Rand/EDIV/SKD_C/IV_C, sends LL_ENC_REQ after the GATT phase (or at
 * event 20 if OURS_AIR_GATT is off) and we only LOG what the stock controller and host do: LL_ENC_RSP, the HCI LE Long
 * Term Key Request (visible in the existing HCIBYTES log), the host's reply, LL_REJECT_EXT_IND or LL_START_ENC_REQ.
 * No key is invented for the controller side and no HCI is injected (Core spec Vol 6 Part B 5.1.3, inferred). */
static struct {
    bool enabled, use_stk, keys_ok, check_keys;
    int state;               /* 0 idle, 1 ENC_REQ sent, 4 START_ENC_RSP sent, 5 link encrypted, 6 ATT read sent, 7 done */
    unsigned start_event;
    uint8_t skd_p[8], iv_p[4]; bool have_rsp;
    uint8_t sk[16], iv[8];   /* sk: MSO-first standard AES key as the spec prints it; iv: IV_C air bytes || IV_P air bytes */
    uint64_t c2p_ctr, p2c_ctr;
} enc;
static const uint8_t enc_rand[8] = { 0x4f, 0x55, 0x52, 0x53, 0x45, 0x4e, 0x43, 0x31 };  /* "OURSENC1" synthetic */
static const uint8_t enc_ediv[2] = { 0x4f, 0x53 };                                      /* synthetic */
static const uint8_t enc_skd_c[8] = { 0x53, 0x4b, 0x44, 0x43, 0x00, 0x00, 0x00, 0x01 }; /* synthetic */
static const uint8_t enc_iv_c[4] = { 0x49, 0x56, 0x43, 0x01 };                          /* synthetic */

static void enc_note(const char *what, const uint8_t *d, unsigned n, int64_t ns)
{
    if (!air_log) { return; }
    fprintf(air_log, "# P> ENC %s t=%" PRId64 " ev=%u pdu=", what, ns, cn.events);
    for (unsigned i = 0; i < n; i++) { fprintf(air_log, "%02x", d[i]); }
    fprintf(air_log, "\n");
}
static void enc_note_rsp(const uint8_t *pl, unsigned len, int64_t ns)
{
    enc_note("LL_ENC_RSP", pl, len, ns);
    if (len >= 13) { memcpy(enc.skd_p, pl + 1, 8); memcpy(enc.iv_p, pl + 9, 4); enc.have_rsp = true; }
    if (enc.use_stk && enc.have_rsp) {
        /* SKD = SKD_P || SKD_C with SKD_C least significant: the LSO-first array is SKD_C(air) || SKD_P(air); AES takes the
         * MSO-first value, i.e. that array reversed. SK = e(STK, SKD) (Core spec Vol 6 Part B 5.1.3 / Vol 6 Part C 1.2). */
        uint8_t skd_lso[16], skd_mso[16];
        memcpy(skd_lso, enc_skd_c, 8); memcpy(skd_lso + 8, enc.skd_p, 8);
        for (int i = 0; i < 16; i++) { skd_mso[i] = skd_lso[15 - i]; }
        ours_aes128_encrypt(smp.stk, skd_mso, enc.sk);
        memcpy(enc.iv, enc_iv_c, 4); memcpy(enc.iv + 4, enc.iv_p, 4);
        enc.keys_ok = true;
        if (air_log) {
            fprintf(air_log, "# C> ENC session key SK (MSO first) ");
            for (int i = 0; i < 16; i++) { fprintf(air_log, "%02x", enc.sk[i]); }
            fprintf(air_log, " IV (air order) ");
            for (int i = 0; i < 8; i++) { fprintf(air_log, "%02x", enc.iv[i]); }
            fprintf(air_log, "\n");
        }
    }
}
static void enc_reset(void)
{
    memset(&enc, 0, sizeof(enc));
    enc.enabled = getenv("OURS_AIR_ENC") != NULL || getenv("OURS_AIR_SMP") != NULL;
    enc.start_event = 20;
}

/* the central's answers to the peripheral's LL control PDUs (Core spec Vol 6 Part B 2.4.2, inferred) */
static void central_answer(const uint8_t *pl, unsigned len, int64_t ns)
{
    /* 9 bytes: the longest PDU built from r is LL_FEATURE_RSP, opcode + the 8 FeatureSet octets. It was r[8] while
     * central_queue(3, r, 9) copied 9 bytes, so FeatureSet octet 7 was read one past the array (stack garbage, 0x0a in every
     * recorded run). All 9 bytes start at zero; the other PDUs built from r are at most 6 bytes long and are unchanged. */
    uint8_t r[9] = { 0 };
    unsigned op = len ? pl[0] : 0xff;

    switch (op) {
    case 0x0c: /* LL_VERSION_IND -> ours */
        r[0] = 0x0c; r[1] = 0x0d; r[2] = 0xff; r[3] = 0xff; r[4] = 0; r[5] = 0;
        central_queue(3, r, 6);
        break;
    case 0x08: case 0x0e: /* LL_FEATURE_REQ / LL_PERIPHERAL_FEATURE_REQ -> LL_FEATURE_RSP, no features */
        r[0] = 0x09;
        if (getenv("OURS_AIR_ENC") || getenv("OURS_AIR_SMP")) {
            r[1] = 0x01; /* B2 HARNESS ASSUMPTION: our central claims LE Encryption (feature bit 0, Core spec Vol 6 Part B 4.6.1, inferred) */
        }
        r[8] = 0x00; /* FeatureSet octet 7: no feature bit set; explicit, because the byte is part of the 9-byte PDU */
        central_queue(3, r, 9);
        break;
    case 0x14: /* LL_LENGTH_REQ -> LL_LENGTH_RSP (27/328/27/328) */
        { uint8_t l[9] = { 0x15, 0x1b, 0, 0x48, 1, 0x1b, 0, 0x48, 1 }; central_queue(3, l, 9); }
        break;
    case 0x02: /* LL_TERMINATE_IND: the central just stops (ack is implicit) */
        cn.active = false; cn.ended = true;
        if (air_log) fprintf(air_log, "# P> LL_TERMINATE_IND ErrorCode=0x%02x t=%" PRId64 "\n", len > 1 ? pl[1] : 0, ns);
        break;
    case 0x04: /* LL_ENC_RSP: SKD_P(8) IV_P(4) (B2a: observed and logged only) */
        enc_note_rsp(pl, len, ns);
        break;
    case 0x05: /* LL_START_ENC_REQ (the controller got a positive LTK reply): B2a logs it and stops */
        enc_note("LL_START_ENC_REQ received (the host replied with a key)", pl, len, ns);
        if (enc.use_stk && enc.keys_ok && enc.state == 1) {
            uint8_t rsp = 0x06; /* LL_START_ENC_RSP: the model's HW CCM adds the MIC when delivering it (see conn_event) */
            central_queue(3, &rsp, 1);
            enc.state = 4; enc.check_keys = true;
        }
        break;
    case 0x11: /* LL_REJECT_EXT_IND: rejected opcode, error code */
        enc_note("LL_REJECT_EXT_IND", pl, len, ns);
        break;
    case 0x0d: /* LL_REJECT_IND: error code */
        enc_note("LL_REJECT_IND", pl, len, ns);
        break;
    case 0x06: /* LL_START_ENC_RSP from the peripheral (arrives already decrypted by the model's HW CCM) */
        enc_note("LL_START_ENC_RSP (decrypted by the model, MIC ok)", pl, len, ns);
        if (enc.state == 4) { enc.state = 5; }
        break;
    case 0x07: case 0x03:
        break; /* LL_UNKNOWN_RSP / others: not handled */
    default:   /* everything else: LL_UNKNOWN_RSP */
        r[0] = 0x07; r[1] = op;
        central_queue(3, r, 2);
        break;
    }
}


/* ===================== B1b: ATT/GATT client of ours toward the glasses' RNLink service ===================== */
/* Everything about the service comes from our own notes on the protocol of the glasses' stock firmware (ordinary frame layout and
 * CRC); the ATT PDU layouts are the Core spec's (Vol 3 Part F, inferred).
 * Sequence (priority order: live discovery, benign frame/ACK observation, before any business specifics):
 *   primary service discovery -> find 0000B81D -> characteristic discovery -> descriptor discovery (CCCD of the
 *   notify characteristic 7DB3E235...) -> write CCCD 0x0001 -> read the data characteristic EA8B70D5... (fixed
 *   13-byte greeting) -> write one ordinary frame with ACK request and an unassigned business id -> observe. */
enum { G_OFF, G_SVC, G_CHR, G_DESC, G_CCCD, G_READ, G_FRAME, G_WAIT, G_DONE };

static struct {
    int state;
    bool awaiting;
    unsigned cur, svc_start, svc_end, h_notify, h_data, h_status, h_cccd, start_event, wait_events;
    uint16_t msgno;
    bool enabled;
} gc = { .enabled = true };

static uint16_t crc16_xmodem(const uint8_t *d, unsigned n)
{
    uint16_t c = 0;
    unsigned i, k;

    for (i = 0; i < n; i++) {
        c ^= (uint16_t)d[i] << 8;
        for (k = 0; k < 8; k++) {
            c = (c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1;
        }
    }
    return c;
}

static void att_send(const uint8_t *att, unsigned n)
{
    uint8_t b[4 + 23];

    if (n > 23) {
        return;
    }
    b[0] = n; b[1] = 0; b[2] = 4; b[3] = 0;
    memcpy(b + 4, att, n);
    central_queue(2, b, 4 + n);
}

static void gc_note(const char *what, const uint8_t *d, unsigned n)
{
    unsigned i;

    if (!air_log) {
        return;
    }
    fprintf(air_log, "# C> GATT %s", what);
    for (i = 0; i < n; i++) {
        fprintf(air_log, "%s%02x", i ? "" : " ", d[i]);
    }
    fprintf(air_log, "\n");
}

static bool uuid_is(const uint8_t *le, unsigned ulen, uint32_t first32)
{
    /* 128-bit UUIDs arrive little-endian: canonical first 32 bits are le[15..12] */
    return ulen == 16 && le[15] == (first32 >> 24) && le[14] == ((first32 >> 16) & 0xff) &&
           le[13] == ((first32 >> 8) & 0xff) && le[12] == (first32 & 0xff);
}

static void gc_request(void)
{
    uint8_t r[23];

    switch (gc.state) {
    case G_SVC:  /* Read By Group Type, primary service */
        r[0] = 0x10; r[1] = gc.cur & 0xff; r[2] = gc.cur >> 8; r[3] = 0xff; r[4] = 0xff; r[5] = 0x00; r[6] = 0x28;
        att_send(r, 7);
        break;
    case G_CHR:  /* Read By Type, characteristic declarations inside the service */
        r[0] = 0x08; r[1] = gc.cur & 0xff; r[2] = gc.cur >> 8; r[3] = gc.svc_end & 0xff; r[4] = gc.svc_end >> 8;
        r[5] = 0x03; r[6] = 0x28;
        att_send(r, 7);
        break;
    case G_DESC: /* Find Information after the notify characteristic's value handle */
        r[0] = 0x04; r[1] = gc.cur & 0xff; r[2] = gc.cur >> 8; r[3] = gc.svc_end & 0xff; r[4] = gc.svc_end >> 8;
        att_send(r, 5);
        break;
    case G_CCCD: /* Write Request: notifications on */
        r[0] = 0x12; r[1] = gc.h_cccd & 0xff; r[2] = gc.h_cccd >> 8; r[3] = 0x01; r[4] = 0x00;
        att_send(r, 5);
        break;
    case G_READ: /* Read Request on the data characteristic (fixed greeting) */
        r[0] = 0x0a; r[1] = gc.h_data & 0xff; r[2] = gc.h_data >> 8;
        att_send(r, 3);
        break;
    case G_FRAME: { if (app_on()) { gc.state = G_DONE; return; } /* APP mode: the app client below takes over */
        /* one ordinary RNLink frame (type 1 = ACK requested, no address, business 0xEE unassigned, empty payload) */
        uint8_t f[10] = { 0xaa, 0x55, 0x00, 0x04, 0, 0, 0x01, 0xee, 0, 0 };
        uint16_t crc;

        f[4] = gc.msgno >> 8; f[5] = gc.msgno & 0xff;
        crc = crc16_xmodem(f + 4, 4);
        f[8] = crc >> 8; f[9] = crc & 0xff;
        r[0] = 0x52; r[1] = gc.h_data & 0xff; r[2] = gc.h_data >> 8; /* Write Command (props 0x06: no write response) */
        memcpy(r + 3, f, 10);
        att_send(r, 13);
        gc_note("frame sent (type 1, business 0xee, msgno)", f, 10);
        gc.msgno++;
        gc.state = G_WAIT;
        gc.wait_events = 0;
        return;
    }
    default:
        return;
    }
    gc.awaiting = true;
}

static void gc_advance(int next, unsigned cur)
{
    gc.state = next;
    gc.cur = cur;
    gc.awaiting = false;
}

/* an ATT response / notification / indication from the glasses */
static void gc_on_att(const uint8_t *a, unsigned n)
{
    unsigned op = a[0], i, rl;

    if (op == 0x1b || op == 0x1d) { /* notification / indication: the ACK or any frame the glasses send */
        gc_note(op == 0x1b ? "notification (handle LE16 + value)" : "indication (handle LE16 + value)", a + 1, n - 1);
        if (op == 0x1d) {
            uint8_t c = 0x1e;
            att_send(&c, 1);
        }
        return;
    }
    if (gc.state == G_OFF || gc.state == G_DONE || !gc.awaiting) {
        return;
    }
    if (op == 0x01 && n >= 5) { /* Error Response: request opcode, handle, code */
        unsigned code = a[4];

        gc_note("error response (req op, handle LE16, code)", a + 1, 4);
        if (code == 0x0a) { /* attribute not found = end of this discovery */
            if (gc.state == G_SVC) {
                gc_advance(gc.svc_end ? G_CHR : G_DONE, gc.svc_start);
                if (!gc.svc_end) gc_note("service 0000B81D not found", NULL, 0);
            } else if (gc.state == G_CHR) {
                gc_advance(gc.h_notify ? G_DESC : G_DONE, gc.h_notify + 1);
            } else if (gc.state == G_DESC) {
                gc_advance(G_DONE, 0);
            }
        } else {
            gc_advance(G_DONE, 0);
        }
        return;
    }
    switch (gc.state) {
    case G_SVC:
        if (op == 0x11 && n >= 2) { /* Read By Group Type Response: len, then (start, end, uuid)* */
            rl = a[1];
            for (i = 2; rl >= 6 && i + rl <= n; i += rl) {
                unsigned st = a[i] | (a[i + 1] << 8), en = a[i + 2] | (a[i + 3] << 8);
                bool hit = (rl == 6 && a[i + 4] == 0x1d && a[i + 5] == 0xb8) ||
                           (rl == 20 && uuid_is(a + i + 4, 16, 0x0000b81d));

                gc_note(hit ? "primary service B81D (start, end)" : "primary service other (start, end, uuid)", a + i, rl);
                if (hit) {
                    gc.svc_start = st; gc.svc_end = en;
                }
                gc.cur = en + 1;
            }
            if (gc.svc_end || gc.cur > 0xfffe) {
                gc_advance(gc.svc_end ? G_CHR : G_DONE, gc.svc_start);
            } else {
                gc.awaiting = false; /* ask for the next batch */
            }
        }
        break;
    case G_CHR:
        if (op == 0x09 && n >= 2) { /* Read By Type Response: len, then (decl handle, props, value handle, uuid)* */
            rl = a[1];
            for (i = 2; rl >= 7 && i + rl <= n; i += rl) {
                unsigned vh = a[i + 3] | (a[i + 4] << 8);

                gc_note("characteristic (decl handle, props, value handle, uuid)", a + i, rl);
                if (rl == 21 && uuid_is(a + i + 5, 16, 0x7db3e235)) gc.h_notify = vh;
                if (rl == 21 && uuid_is(a + i + 5, 16, 0xea8b70d5)) gc.h_data = vh;
                if (rl == 21 && uuid_is(a + i + 5, 16, 0xea8b60c5)) gc.h_status = vh;
                gc.cur = (a[i] | (a[i + 1] << 8)) + 1;
            }
            gc.awaiting = false;
        }
        break;
    case G_DESC:
        if (op == 0x05 && n >= 2) { /* Find Information Response: format (1 = 16-bit), then (handle, uuid)* */
            unsigned fmt = a[1], el = fmt == 1 ? 4 : 18;

            for (i = 2; i + el <= n; i += el) {
                unsigned h = a[i] | (a[i + 1] << 8);

                gc_note("descriptor (handle, uuid)", a + i, el);
                if (fmt == 1 && a[i + 2] == 0x02 && a[i + 3] == 0x29 && !gc.h_cccd) {
                    gc.h_cccd = h;
                }
                gc.cur = h + 1;
            }
            if (gc.h_cccd) {
                gc_advance(G_CCCD, 0);
            } else {
                gc.awaiting = false;
            }
        }
        break;
    case G_CCCD:
        if (op == 0x13) {
            gc_note("CCCD write accepted", NULL, 0);
            gc_advance(gc.h_data ? G_READ : G_FRAME, 0);
        }
        break;
    case G_READ:
        if (op == 0x0b) {
            gc_note("read response, data characteristic value", a + 1, n - 1);
            gc_advance(G_FRAME, 0);
        }
        break;
    default:
        break;
    }
}

/* called once per connection event before the central picks its PDU */
static void gc_tick(void)
{
    if (!gc.enabled || cn.qn || cn.events < gc.start_event) {
        return;
    }
    if (gc.state == G_OFF) {
        gc.state = G_SVC; gc.cur = 1; gc.awaiting = false;
    }
    if (gc.state == G_WAIT) {
        if (++gc.wait_events > 120) { /* ~ a few seconds of events with no further traffic */
            gc_note("observation window ended", NULL, 0);
            gc.state = G_DONE;
        }
        return;
    }
    if (gc.state != G_DONE && !gc.awaiting) {
        gc_request();
    }
}

static void enc_tick(void)
{
    uint8_t r[23];
    if (enc.state == 5 && !cn.qn) { /* B2d: one benign encrypted ATT read (Read By Group Type, primary services) */
        static const uint8_t rd[7] = { 0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28 };
        att_send(rd, 7);
        enc.state = 6;
        if (air_log) { fprintf(air_log, "# C> ENC link encrypted (both START_ENC_RSP done); sending one ATT Read By Group Type request encrypted\n"); }
        return;
    }
    if (!enc.enabled || enc.state != 0 || cn.qn || cn.events < enc.start_event) { return; }
    if (gc.enabled && gc.state != G_DONE) { return; }
    if (smp.enabled) {
        if (!smp.have_stk) { return; }
        enc.use_stk = true;
        memset(r + 1, 0, 8); memset(r + 9, 0, 2);   /* STK: Rand and EDIV are zero (Core spec Vol 3 Part H 2.4.4.1, inferred) */
        r[0] = 0x03; memcpy(r + 11, enc_skd_c, 8); memcpy(r + 19, enc_iv_c, 4);
        central_queue(3, r, 23);
        enc.state = 1;
        if (air_log) { fprintf(air_log, "# C> ENC LL_ENC_REQ with the STK queued at event %u (Rand=0, EDIV=0)\n", cn.events); }
        return;
    }
    r[0] = 0x03; memcpy(r + 1, enc_rand, 8); memcpy(r + 9, enc_ediv, 2); memcpy(r + 11, enc_skd_c, 8); memcpy(r + 19, enc_iv_c, 4);
    central_queue(3, r, 23);
    enc.state = 1;
    if (air_log) { fprintf(air_log, "# C> ENC LL_ENC_REQ queued at event %u (synthetic Rand OURSENC1, EDIV 0x4f53, SKD_C/IV_C synthetic)\n", cn.events); }
}

static void gc_reset(void)
{
    memset(&gc, 0, sizeof(gc));
    gc.enabled = getenv("OURS_AIR_GATT") != NULL || getenv("OURS_AIR_APP") != NULL;
    gc.start_event = 12; /* after the firmware's own LL exchange has settled */
    enc_reset();
    smp_reset();
    app_reset();
}

/* The glasses' host stack acts as a GATT client toward us (it sent ATT Read By Group Type): we are a bare
 * central with no GATT server, so we answer requests the way a server with no attributes would
 * (Core spec Vol 3 Part F 3.4.1.1 Error Response, inferred; ATT MTU stays the default 23). */
static void central_att(const uint8_t *pl, unsigned len)
{
    uint8_t r[16];
    unsigned op, l2len, cid;

    if (len < 5) {
        return;
    }
    l2len = pl[0] | (pl[1] << 8);
    cid = pl[2] | (pl[3] << 8);
    if (cid == 6 && l2len + 4 <= len && l2len >= 1) { /* Security Manager channel */
        smp_on(pl + 4, l2len);
        return;
    }
    if (cid != 4 || l2len + 4 > len || l2len < 1) {
        return;
    }
    op = pl[4];
    if (op == 0x13 && app_on() && app_authed()) { if (air_log) { fprintf(air_log, "# P> APP ATT Write Response ev=%u\n", cn.events); } return; }
    if (op == 0x03 && app_on() && l2len >= 3) { /* ATT Exchange MTU Response */
        app_mtu_note(pl[5] | (pl[6] << 8));
        return;
    }
    if (op == 0x1b && app_on() && l2len >= 3 && (pl[5] | (pl[6] << 8)) == gc.h_notify) { /* notification of the RNLink notify characteristic */
        app_rx(pl + 7, l2len - 3);
        return;
    }
    if ((op & 1) && enc.state == 6) { /* reply to our encrypted ATT read (decrypted by the model's HW CCM) */
        if (air_log) {
            fprintf(air_log, "# P> ENC ATT reply to the encrypted request: ");
            for (unsigned i = 0; i < l2len; i++) { fprintf(air_log, "%02x", pl[4 + i]); }
            fprintf(air_log, "\n");
        }
        enc.state = 7;
        return;
    }
    if (op & 1) { /* odd opcodes: responses, notifications, indications -> our client */
        gc_on_att(pl + 4, l2len);
        return;
    }
    if (op == 0x02) { /* Exchange MTU Request -> Response, MTU 23 */
        uint8_t m[7] = { 3, 0, 4, 0, 0x03, 0x17, 0x00 };
        central_queue(2, m, 7);
    } else if (op == 0x04 || op == 0x06 || op == 0x08 || op == 0x0a || op == 0x0c || op == 0x0e || op == 0x10 ||
               op == 0x12 || op == 0x16 || op == 0x18) {
        unsigned h = l2len >= 3 ? pl[5] | (pl[6] << 8) : 0;
        unsigned err = (op == 0x04 || op == 0x06 || op == 0x08 || op == 0x10) ? 0x0a : (op == 0x12 ? 0x03 : 0x01);

        r[0] = 9 - 4; r[1] = 0; r[2] = 4; r[3] = 0; r[4] = 0x01; r[5] = op; r[6] = h & 0xff; r[7] = h >> 8; r[8] = err;
        central_queue(2, r, 9);
    }
}

/* ===================== B2 SMP: LE legacy Just Works pairing, our central as initiator (env OURS_AIR_SMP=1) =====================
 * HARNESS ASSUMPTION: our own spec-based SMP code (Core spec Vol 3 Part H 2.3-2.4, 3.5, inferred), synthetic values only.
 * c1/s1 are checked against the Core spec sample data by tests/ours/run-air-test.sh. This part stops once the STK is derived
 * and logged; starting encryption with it is the next step. We never send SC (no LE Secure Connections bit), so the
 * pairing is legacy; if the stock host demands more, it answers Pairing Failed and we stop and log the reason. */
static const uint8_t smp_mrand[16] = { 0x4f, 0x55, 0x52, 0x53, 0x2d, 0x53, 0x4d, 0x50, 0x2d, 0x4d, 0x52, 0x41, 0x4e, 0x44, 0x2d, 0x31 }; /* "OURS-SMP-MRAND-1" */

static void smp_log(const char *dir, const char *what, const uint8_t *d, unsigned n)
{
    if (!air_log) { return; }
    fprintf(air_log, "# %s SMP %s ev=%u pdu=", dir, what, cn.events);
    for (unsigned i = 0; i < n; i++) { fprintf(air_log, "%02x", d[i]); }
    fprintf(air_log, "\n");
}
static void rev16(uint8_t *o, const uint8_t *i) { for (int k = 0; k < 16; k++) { o[k] = i[15 - k]; } }
static void smp_send(const uint8_t *pdu, unsigned n, const char *what)
{
    uint8_t b[4 + 24];
    if (n > 24) { return; }
    b[0] = n; b[1] = 0; b[2] = 6; b[3] = 0;
    memcpy(b + 4, pdu, n);
    central_queue(2, b, 4 + n);
    smp_log("C>", what, pdu, n);
}
/* c1 over our values; k = TK = 0 (Just Works), all MSO first */
static void smp_confirm(const uint8_t rnd[16], uint8_t out[16])
{
    uint8_t tk[16] = { 0 }, preq_m[7], pres_m[7], ia_m[6], ra_m[6];
    for (int i = 0; i < 7; i++) { preq_m[i] = smp.preq[6 - i]; pres_m[i] = smp.pres[6 - i]; }
    for (int i = 0; i < 6; i++) { ia_m[i] = central_addr[5 - i]; ra_m[i] = last_adva[5 - i]; }
    ours_smp_c1(tk, rnd, preq_m, pres_m, 0 /* our address: public */, (int)last_txadd, ia_m, ra_m, out);
}
static void smp_fail(const char *why)
{
    smp.state = S_FAIL;
    if (air_log) { fprintf(air_log, "# C> SMP stopped: %s (ev=%u)\n", why, cn.events); }
}
static void smp_on(const uint8_t *d, unsigned n)
{
    uint8_t out[16], pdu[17], tmp[16], zero[16] = { 0 };

    if (!smp.enabled && !getenv("OURS_AIR_SMP")) { return; }
    {   static const char *names[] = { "?", "Pairing Request", "Pairing Response", "Pairing Confirm", "Pairing Random",
                                       "Pairing Failed", "Encryption Information", "Central Identification",
                                       "Identity Information", "Identity Address Information", "Signing Information",
                                       "Security Request", "Pairing Public Key", "Pairing DHKey Check", "Keypress Notification" };
        smp_log("P>", d[0] < 15 ? names[d[0]] : "unknown", d, n);
    }
    if (!smp.enabled) { return; }
    switch (d[0]) {
    case 0x02: /* Pairing Response */
        if (smp.state != S_REQ || n < 6) { return; }
        memcpy(smp.pres, d, n < 7 ? n : 7);
        if (n < 7) { smp_fail("short Pairing Response"); return; }
        smp.keysize = d[4] < 16 ? d[4] : 16;
        if (d[2] != 0) { smp_fail("host asks for OOB pairing (not supported)"); return; }
        if (air_log) {
            fprintf(air_log, "# P> SMP response: IO=0x%02x OOB=%u AuthReq=0x%02x (bonding %u, MITM %u, SC %u) MaxKey=%u InitKeyDist=0x%02x RespKeyDist=0x%02x\n",
                    d[1], d[2], d[3], d[3] & 3, (d[3] >> 2) & 1, (d[3] >> 3) & 1, d[4], d[5], d[6]);
        }
        memcpy(smp.mrand, smp_mrand, 16);
        smp_confirm(smp.mrand, out);
        pdu[0] = 0x03; rev16(pdu + 1, out);
        smp_send(pdu, 17, "Pairing Confirm");
        smp.state = S_CONF;
        break;
    case 0x03: /* Pairing Confirm (peripheral) */
        if (smp.state != S_CONF || n < 17) { return; }
        rev16(smp.sconf, d + 1); smp.have_sconf = true;
        pdu[0] = 0x04; rev16(pdu + 1, smp.mrand);
        smp_send(pdu, 17, "Pairing Random");
        smp.state = S_RAND;
        break;
    case 0x04: /* Pairing Random (peripheral) */
        if (smp.state != S_RAND || n < 17 || !smp.have_sconf) { return; }
        rev16(smp.srand, d + 1);
        smp_confirm(smp.srand, out);
        if (memcmp(out, smp.sconf, 16)) {
            if (air_log) { fprintf(air_log, "# P> SMP confirm check: MISMATCH (host's confirm != our c1(TK=0, Srand))\n"); }
            pdu[0] = 0x05; pdu[1] = 0x04; smp_send(pdu, 2, "Pairing Failed (reason 0x04 Confirm Value Failed)");
            smp_fail("confirm value mismatch");
            return;
        }
        if (air_log) { fprintf(air_log, "# P> SMP confirm check: MATCH (host's confirm == our c1(TK=0, Srand))\n"); }
        ours_smp_s1(zero, smp.srand, smp.mrand, tmp);   /* STK = s1(TK, Srand, Mrand) */
        memcpy(smp.stk, tmp, 16);
        for (unsigned i = 0; i < 16 - smp.keysize; i++) { smp.stk[i] = 0; } /* MSO octets zeroed for keys < 128 bit */
        smp.have_stk = true;
        smp.state = S_DONE;
        if (air_log) {
            fprintf(air_log, "# C> SMP STK derived (synthetic run, MSO first, key size %u): ", smp.keysize);
            for (int i = 0; i < 16; i++) { fprintf(air_log, "%02x", smp.stk[i]); }
            fprintf(air_log, "\n");
        }
        break;
    case 0x05: /* Pairing Failed */
        if (air_log) { fprintf(air_log, "# P> SMP Pairing Failed reason=0x%02x\n", n > 1 ? d[1] : 0); }
        smp_fail("Pairing Failed from the host");
        break;
    case 0x07: /* Central Identification from the host = the end of the responder's key distribution */
        if (smp.dist && !smp.dist_sent && smp.state == S_DONE) {
            /* Initiator key distribution (Core spec Vol 3 Part H 3.6.1, inferred): the Pairing Response negotiated InitKeyDist
             * EncKey, so after the responder's keys we send OUR Encryption Information (LTK, LSO first) and Central
             * Identification (EDIV, Rand). SYNTHETIC values (HARNESS ASSUMPTION).
             * One run, both PDUs on the encrypted link. */
            static const uint8_t ltk[16] = { 'O','U','R','S','-','L','T','K','-','0','0','0','0','0','0','1' };
            static const uint8_t ediv_rand[10] = { 0x53, 0x4f, 'O','U','R','S','R','N','D','1' };
            uint8_t e[17], c[11];
            e[0] = 0x06; memcpy(e + 1, ltk, 16);
            c[0] = 0x07; memcpy(c + 1, ediv_rand, 10);
            smp.dist_sent = true;
            smp_send(e, 17, "Encryption Information (our synthetic LTK)");
            smp_send(c, 11, "Central Identification (our synthetic EDIV/Rand)");
        }
        break;
    default:
        break; /* other PDUs (Security Request etc.) are only logged in this step */
    }
}
static void smp_tick(void)
{
    static const uint8_t req[7] = { 0x01, 0x03 /* NoInputNoOutput */, 0x00 /* no OOB */, 0x01 /* bonding, no MITM, no SC */,
                                    0x10, 0x01 /* init: EncKey */, 0x01 /* resp: EncKey */ };
    if (!smp.enabled || smp.state != S_OFF || cn.qn || cn.events < smp.start_event) { return; }
    if (gc.enabled && gc.state != G_DONE) { return; }
    /* Late-bond order (env OURS_AIR_LATEBOND=1): the app exchange (version, proof) and the create-bond write come first on the
     * unencrypted link; pairing, encryption and our key distribution start only after the create-bond write was sent. */
    if (smp.latebond && !app_cb_done()) { return; }
    memcpy(smp.preq, req, 7);
    smp_send(req, 7, "Pairing Request");
    smp.state = S_REQ;
}
static void smp_reset(void)
{
    memset(&smp, 0, sizeof(smp));
    smp.enabled = getenv("OURS_AIR_SMP") != NULL;
    smp.dist = getenv("OURS_AIR_SMP_DIST") != NULL;
    smp.latebond = getenv("OURS_AIR_LATEBOND") != NULL;
    smp.start_event = 20;
}

/* ===================== B3 app protocol client (env OURS_AIR_APP=1) =====================
 * HARNESS ASSUMPTION: our virtual central speaks the RNLink/AA55 app protocol to the stock glasses over service B81D, from OUR
 * OWN NOTES on that protocol only: frame layout, CRC and chunking (ordinary frame layout, ACK field schema, ATT chunking =
 * consecutive bytes with no extra header); version and proof messages (version request fields, proof = SHA-256(R || P || G || S),
 * S the fixed 16-byte program constant of the vendor's application protocol, see app_S below). Synthetic identity values only. Every frame we send is logged "# C> APP ..." and every frame
 * we receive "# P> APP ...". STOP rules: no version reply, a wrong proof, or anything unexpected -> log and stop; we never forge,
 * retry blindly or send anything beyond the listed sequence. The firmware is stock and unchanged. */
enum { A_OFF, A_MTU, A_VER, A_AUTH, A_AUTHED, A_DONE, A_STOP };
static struct {
    bool enabled;
    int state;
    uint16_t msgno;
    uint8_t tx[160]; unsigned txlen, txoff;
    uint8_t rx[16384]; unsigned rxlen;
    uint8_t P[6], G[6], R[4];
    bool have_g;
    unsigned wait, observe, settle;
    unsigned started;
    bool mtu_ok;
    bool ackprobe, probe_sent, bondq, bondq_sent, createbond, cb_sent, synctime, reqgen, rg_stat_sent, rg_set_sent, dashupd, du_sent;
    unsigned slreq, sl_sent;   /* OURS_AIR_APP_SYSLOGREQ=<n>: send biz 0x10 A1 00 00 12 n times (1 or 2) */
    int du_mode; char du_widgets[24];
    unsigned st_count; int64_t st_t0;
} app;
static const uint8_t app_P[6] = { 0x4f, 0x55, 0x52, 0x53, 0x00, 0x01 };            /* synthetic peer protocol identifier "OURS" 00 01 */
static const uint8_t app_R[4] = { 0x4f, 0x55, 0x52, 0x31 };                          /* synthetic request random "OUR1" */
static const uint8_t app_S[16] = { 0x07, 0x12, 0xc8, 0xad, 0x27, 0x74, 0x41, 0x95, 0xde, 0x5f, 0xa1, 0xea, 0x6d, 0x02, 0x5f, 0xb8 }; /* the vendor protocol's fixed constant S (see NOTICE 4a) */

static bool app_on(void) { return app.enabled; }
static bool app_authed(void) { return app.state >= A_AUTHED; }
static bool app_cb_done(void) { return app.cb_sent; }
static void app_mtu_note(unsigned mtu)
{
    if (air_log) { fprintf(air_log, "# P> APP ATT Exchange MTU Response: server MTU %u\n", mtu); }
    app.mtu_ok = true;
}
static void app_log(const char *dir, const char *what, const uint8_t *d, unsigned n)
{
    if (!air_log) { return; }
    fprintf(air_log, "# %s APP %s ev=%u len=%u hex=", dir, what, cn.events, n);
    for (unsigned i = 0; i < n && i < 160; i++) { fprintf(air_log, "%02x", d[i]); }
    if (n > 160) { fprintf(air_log, "...(+%u bytes)", n - 160); }
    fprintf(air_log, "\n");
    if (n > 40 && !strcmp(dir, "P>") && !strcmp(what, "frame")) {   /* readable view of pushed JSON-carrying frames */
        fprintf(air_log, "# P> APP text: ");
        for (unsigned i = 0; i < n && i < 400; i++) { fputc(d[i] >= 0x20 && d[i] < 0x7f ? d[i] : '.', air_log); }
        fprintf(air_log, "\n");
    }
}
static void app_stop(const char *why)
{
    app.state = A_STOP;
    if (air_log) { fprintf(air_log, "# C> APP stopped: %s (ev=%u)\n", why, cn.events); }
}
/* queue one ordinary frame (type T, no address): AA55 L msgno T business payload CRC */
static void app_frame(uint8_t type, uint8_t business, const uint8_t *pl, unsigned n, const char *what)
{
    uint8_t *f = app.tx; uint16_t L = 4 + n, crc;
    if (app.txlen > app.txoff || 6 + L > sizeof(app.tx)) { app_stop("tx buffer busy or frame too large"); return; }
    f[0] = 0xaa; f[1] = 0x55; f[2] = L >> 8; f[3] = L & 0xff; f[4] = app.msgno >> 8; f[5] = app.msgno & 0xff;
    f[6] = type; f[7] = business; memcpy(f + 8, pl, n);
    crc = crc16_xmodem(f + 4, L); f[4 + L] = crc >> 8; f[5 + L] = crc & 0xff;
    app.txlen = 6 + L; app.txoff = 0;
    app_log("C>", what, f, app.txlen);
    app.msgno++;
}
static void app_ack(uint16_t msgno, uint8_t business)
{
    uint8_t f[10] = { 0x55, 0xaa, 0x00, 0x04, msgno >> 8, msgno & 0xff, 0x00, business, 0, 0 };
    uint16_t crc = crc16_xmodem(f + 4, 4);
    uint8_t r[13];
    f[8] = crc >> 8; f[9] = crc & 0xff;
    if (app.txlen > app.txoff) { return; } /* busy: the ACK is skipped (logged below) */
    memcpy(app.tx, f, 10); app.txlen = 10; app.txoff = 0;
    (void)r;
    app_log("C>", "ACK frame for a glasses frame that asked for one", f, 10);
}
static unsigned tlv(uint8_t *o, uint8_t tag, const uint8_t *v, unsigned n) { o[0] = tag; o[1] = n >> 8; o[2] = n & 0xff; memcpy(o + 3, v, n); return 3 + n; }
static void app_send_version(void)
{
    uint8_t b[128]; unsigned n = 3; uint8_t one = 1;
    n += tlv(b + n, 0x10, &one, 1);                              /* protocol version 1 (host seed value) */
    n += tlv(b + n, 0x11, app_P, 6);                             /* peer protocol identifier */
    n += tlv(b + n, 0x12, (const uint8_t *)"OursPhone", 9);      /* peer name */
    n += tlv(b + n, 0x13, &one, 1);                              /* peer device type 1 (host seed value) */
    n += tlv(b + n, 0x16, (const uint8_t *)"Ours", 4);           /* manufacturer */
    n += tlv(b + n, 0x17, (const uint8_t *)"EmuCentral", 10);    /* model */
    n += tlv(b + n, 0x1b, &one, 1);                              /* peer bond relation 1 (spec fixture value; fresh run NAND copy) */
    b[0] = 0x11; b[1] = (n - 3) >> 8; b[2] = (n - 3) & 0xff;
    memcpy(app.P, app_P, 6);
    app_frame(0x00, 0x10, b, n, "version request (business 0x10, selector 0x11)");
    app.state = A_VER; app.wait = 0;
}
static void app_send_auth(void)
{
    uint8_t b[64], in[32], h[32]; unsigned n = 3;
    memcpy(app.R, app_R, 4);
    memcpy(in, app.R, 4); memcpy(in + 4, app.P, 6); memcpy(in + 10, app.G, 6); memcpy(in + 16, app_S, 16);
    ours_sha256(in, 32, h);
    n += tlv(b + n, 0x10, app.R, 4);
    n += tlv(b + n, 0x11, h, 32);
    b[0] = 0x18; b[1] = (n - 3) >> 8; b[2] = (n - 3) & 0xff;
    app_frame(0x00, 0x10, b, n, "proof request (business 0x10, selector 0x18)");
    app.state = A_AUTH; app.wait = 0;
}
/* walk TLVs of an inner payload (selector, BE16 outer length, then tag:u8 len:BE16 value) */
static bool tlv_get(const uint8_t *pl, unsigned n, uint8_t tag, const uint8_t **v, unsigned *vl)
{
    unsigned o = 3;
    while (o + 3 <= n) {
        unsigned l = (pl[o + 1] << 8) | pl[o + 2];
        if (o + 3 + l > n) { return false; }
        if (pl[o] == tag) { *v = pl + o + 3; *vl = l; return true; }
        o += 3 + l;
    }
    return false;
}
static void app_on_frame(const uint8_t *f, unsigned total)
{
    uint8_t T = f[6]; unsigned A = (T >> 1) & 1, sp = (T > 0x7f) ? 4 : 0, bo = 7 + A + sp, H = 4 + A + ((T & 4) ? 4 : 0);
    unsigned L = (f[2] << 8) | f[3], pn = L >= H ? L - H : 0;
    const uint8_t *pl = f + 4 + H, *v; unsigned vl;
    uint8_t business;
    if (bo >= total) { app_log("P>", "frame too short for its flags, dropped", f, total); return; }
    business = f[bo];
    app_log("P>", "frame", f, total);
    if (getenv("OURS_AIR_APP_RAWLOG") && (business == 0x10 || business == 0x11)) {   /* full-length hex of every glasses frame on business 0x10/0x11, one per line, virtual ms */
        static FILE *rawlog;
        if (!rawlog) { rawlog = fopen(getenv("OURS_AIR_APP_RAWLOG"), "w"); }
        if (rawlog) {
            fprintf(rawlog, "t=%" PRId64 "ms ev=%u msgno=%u type=0x%02x business=0x%02x payload_len=%u hex=", qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), cn.events, (f[4] << 8) | f[5], T, business, pn);
            for (unsigned i = 0; i < total; i++) { fprintf(rawlog, "%02x", f[i]); }
            fprintf(rawlog, "\n"); fflush(rawlog);
        }
    }
    if (air_log) { fprintf(air_log, "# P> APP decode: msgno=%u type=0x%02x business=0x%02x payload_len=%u\n", (f[4] << 8) | f[5], T, business, pn); }
    if (business == 0x10 && pn >= 3) {
        if (pl[0] == 0x11 && app.state == A_VER) {
            if (tlv_get(pl, pn, 0x11, &v, &vl) && vl == 6) {
                memcpy(app.G, v, 6); app.have_g = true;
                if (air_log) { fprintf(air_log, "# P> APP version reply: tags present:"); for (unsigned o = 3; o + 3 <= pn; o += 3 + ((pl[o + 1] << 8) | pl[o + 2])) fprintf(air_log, " 0x%02x(len %u)", pl[o], (pl[o + 1] << 8) | pl[o + 2]); fprintf(air_log, "\n"); }
                app_send_auth();
            } else { app_stop("version reply without a 6-byte tag 0x11"); }
        } else if (pl[0] == 0x19 && app.state == A_AUTH) {
            const uint8_t *r2, *pr; unsigned rl, prl;
            if (tlv_get(pl, pn, 0x10, &r2, &rl) && rl == 4 && tlv_get(pl, pn, 0x11, &pr, &prl) && prl == 32) {
                uint8_t in[32], h[32];
                memcpy(in, r2, 4); memcpy(in + 4, app.P, 6); memcpy(in + 10, app.G, 6); memcpy(in + 16, app_S, 16);
                ours_sha256(in, 32, h);
                if (!memcmp(h, pr, 32)) {
                    if (air_log) { fprintf(air_log, "# P> APP AUTH OUTCOME: the glasses' proof (selector 0x19) MATCHES SHA-256(R' || P || G || S): authentication exchange complete\n"); }
                    app.state = A_AUTHED; app.observe = 0;
                } else {
                    if (air_log) { fprintf(air_log, "# P> APP AUTH OUTCOME: the glasses' proof DIFFERS from our SHA-256(R' || P || G || S)\n"); }
                    app_stop("glasses proof mismatch (we do not retry or alter anything)");
                }
            } else { app_stop("proof reply without the expected tags 0x10 (4) and 0x11 (32)"); }
        } else if (pl[0] == 0x17 || pl[0] == 0x15) {
            if (air_log) { fprintf(air_log, "# P> APP business 0x10 status selector 0x%02x bytes:", pl[0]); for (unsigned i = 3; i < pn; i++) fprintf(air_log, " %02x", pl[i]); fprintf(air_log, "\n"); }
        }
    }
    if (app.synctime && app.st_count < 8 && business == 0x0f && pn > 8 && memmem(pl, pn, "\"sync_time\"", 11)) {
        /* Reply to EVERY pushed sync_time request (the stock app answers each push; at most 8 here).
         * Launcher type 5 wrapper, business 0x0f (sync-time reply). SYNTHETIC time: 946684800 (2000-01-01T00:00:00Z)
         * plus the whole VIRTUAL seconds since our first reply, offset 0, UTC; never the host clock. The first reply is exactly 946684800. */
        char js[160]; uint8_t b[200]; unsigned n = 0, jl;
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        unsigned long utc;
        if (!app.st_count) { app.st_t0 = now; }
        utc = 946684800ul + (unsigned long)((now > app.st_t0) ? (now - app.st_t0) / 1000000000ll : 0);   /* a damaged snapshot cannot make the time negative */
        jl = (unsigned)snprintf(js, sizeof(js), "{\"cmd\":\"sync_time\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"{\\\"utc\\\":\\\"%lu\\\",\\\"offset\\\":0,\\\"timezone\\\":\\\"UTC\\\"}\"}}", utc);
        app.st_count++;
        if (jl > 127 || jl >= sizeof(js)) {   /* a one-byte varint holds at most 127 */
            if (air_log) { fprintf(air_log, "# C> APP sync_time reply not sent: the JSON text is %u bytes (limit 127)\n", jl); }
        } else {
            b[n++] = 0x08; b[n++] = 0x01; b[n++] = 0x10; b[n++] = 0x05; b[n++] = 0x1a; b[n++] = (uint8_t)jl;   /* jl < 128: one-byte varint */
            memcpy(b + n, js, jl); n += jl; b[n++] = 0x22; b[n++] = 0x00;
            app_frame(0x00, 0x0f, b, n, "sync_time reply (business 0x0f, launcher type 5, synthetic time 946684800 UTC + virtual seconds since first reply)");
        }
    }
    if (T & 1) { app_ack((f[4] << 8) | f[5], business); }
}
static void app_rx(const uint8_t *d, unsigned n)
{
    if (!app.enabled || app.rxlen + n > sizeof(app.rx)) { app.rxlen = 0; return; }
    memcpy(app.rx + app.rxlen, d, n); app.rxlen += n;
    for (;;) {
        unsigned L, total;
        if (app.rxlen >= 2 && app.rx[0] == 0x55 && app.rx[1] == 0xaa) { /* reverse-magic ACK, 10 bytes */
            if (app.rxlen < 10) { return; }
            app_log("P>", "ACK frame", app.rx, 10);
            memmove(app.rx, app.rx + 10, app.rxlen - 10); app.rxlen -= 10; continue;
        }
        if (app.rxlen < 4) { return; }
        if (app.rx[0] != 0xaa || app.rx[1] != 0x55) { app_log("P>", "unsynchronised bytes dropped", app.rx, app.rxlen); app.rxlen = 0; return; }
        L = (app.rx[2] << 8) | app.rx[3]; total = L + 6;
        if (L < 4 || total > sizeof(app.rx)) { app_log("P>", "implausible length, buffer cleared", app.rx, app.rxlen); app.rxlen = 0; return; }
        if (app.rxlen < total) { return; }
        if (crc16_xmodem(app.rx + 4, L) != ((app.rx[4 + L] << 8) | app.rx[5 + L])) { app_log("P>", "frame with BAD CRC dropped", app.rx, total); }
        else { app_on_frame(app.rx, total); }
        memmove(app.rx, app.rx + total, app.rxlen - total); app.rxlen -= total;
    }
}
static void app_tick(void)
{
    if (!app.enabled || app.state == A_STOP || app.state == A_DONE) { return; }
    if (app.txlen > app.txoff) { /* next ATT Write Command chunk (<= 20 bytes at the default MTU 23) */
        if (!cn.qn) {
            uint8_t r[23]; unsigned c = app.txlen - app.txoff; if (c > 20) { c = 20; }
            r[0] = 0x52; r[1] = gc.h_data & 0xff; r[2] = gc.h_data >> 8; memcpy(r + 3, app.tx + app.txoff, c);
            att_send(r, 3 + c); app.txoff += c;
        }
        return;
    }
    if (app.state == A_OFF) {
        if (gc.state != G_DONE || !gc.h_data || !gc.h_notify) { return; }
        if (smp.enabled && !smp.latebond && enc.state < 7 && smp.state != S_FAIL) { return; } /* pair and encrypt first, then the app protocol */
        if (cn.qn) { return; }
        app.started = cn.events;
        /* The real app negotiates the ATT MTU first: the firmware's RNLink chunk budget is 23 until an MTU event sets it to
         * MTU-3 (chunk budget). Without it the firmware chunks at 23 value
         * bytes while the default ATT MTU of 23 carries 20 (each notification would lose 3 bytes). We ask for MTU 23, which
         * fits one LL data PDU, so the budget becomes 20. HARNESS ASSUMPTION: client MTU value. */
        { static const uint8_t rq[3] = { 0x02, 0x17, 0x00 }; att_send(rq, 3); }
        app_log("C>", "ATT Exchange MTU Request (client MTU 23)", (const uint8_t[]){ 0x02, 0x17, 0x00 }, 3);
        app.state = A_MTU; app.wait = 0;
        return;
    }
    if (app.state == A_MTU) {
        if (!app.mtu_ok) { if (++app.wait > 100) { app_stop("no ATT MTU response within 100 events"); } return; }
        if (++app.settle > 15) { app_send_version(); } /* let the firmware's MTU event update its chunk budget */
        return;
    }
    if (app.state == A_VER || app.state == A_AUTH) {
        if (++app.wait > 300) { app_stop(app.state == A_VER ? "no version reply within 300 events" : "no proof reply within 300 events"); }
        return;
    }
    if (app.state == A_AUTHED && app.ackprobe && !app.probe_sent && app.observe == 20) {
        /* S2 (read-only probe 2): ONE ordinary frame, business 0x0c, empty payload, flags 01 (ACK
         * requested): AA55 0004 msgno 01 0c CRC. Expect only the generic ACK. Sent once, nothing else. */
        static const uint8_t none[1] = { 0 };
        app.probe_sent = true;
        app_frame(0x01, 0x0c, none, 0, "ACK probe (business 0x0c, empty payload, ACK requested)");
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && app.createbond && !app.cb_sent && app.observe == 20 && gc.h_status && !cn.qn) {
        /* Create-bond write (leaves the pairing screen): the stock phone's
         * raw 4 bytes `12 00 01 00` (tag 0x12, BE16 length 1, value 00; the observed connect sequence) as an ATT Write Request
         * (with response) to pairedChar, no AA55 framing. Sent once. */
        uint8_t r[7] = { 0x12, gc.h_status & 0xff, gc.h_status >> 8, 0x12, 0x00, 0x01, 0x00 };
        app.cb_sent = true;
        att_send(r, 7);
        app_log("C>", "create-bond write (ATT Write Request to pairedChar, value 12 00 01 00)", r, 7);
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && app.bondq && !app.bondq_sent && app.observe == (smp.latebond ? 80 : 40)) {
        /* S1 (read-only probe 1): ONE frame, business 0x10, inner
         * payload `1b 00 00` (a conservative empty-body bond query),
         * flags 00. The reply (selector 0x17, two raw bytes) is logged raw by app_on_frame. Sent once, nothing else. */
        static const uint8_t q[3] = { 0x1b, 0x00, 0x00 };
        app.bondq_sent = true;
        app_frame(0x00, 0x10, q, 3, "stored-bond query (business 0x10, selector 0x1b, body 1b 00 00)");
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && app.reqgen && (!app.rg_stat_sent || !app.rg_set_sent) && (app.observe == 250 || app.observe == 300)) {
        /* The two read-only requests, once each, one run.
         * request_general_status = launcher type 1, request_general_settings = launcher type 4, business 0x0f, flags 00, payload exactly
         * {"cmd":...,"payload":{"value":0,"mode":0,"data":""}} (the launcher command envelope of the stock app; the
         * status frame wrapper 08 01 10 <type> 1a <len> JSON, no 22 00). */
        const char *cmd = (app.observe == 250) ? "request_general_status" : "request_general_settings";
        uint8_t ty = (app.observe == 250) ? 0x01 : 0x04;
        char js[128]; uint8_t b[160]; unsigned n = 0, jl;
        jl = (unsigned)snprintf(js, sizeof(js), "{\"cmd\":\"%s\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"\"}}", cmd);
        b[n++] = 0x08; b[n++] = 0x01; b[n++] = 0x10; b[n++] = ty; b[n++] = 0x1a; b[n++] = (uint8_t)jl;
        memcpy(b + n, js, jl); n += jl;
        if (app.observe == 250) { app.rg_stat_sent = true; } else { app.rg_set_sent = true; }
        app_frame(0x00, 0x0f, b, n, (ty == 1) ? "request_general_status (business 0x0f, launcher type 1)" : "request_general_settings (business 0x0f, launcher type 4)");
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && app.slreq && app.sl_sent < app.slreq && (app.observe == 250 || app.observe == 252)) {
        /* Syslog-pull probe (emulator only): the biz 0x10 syslog-pull request, payload exactly
         * A1 00 00 12 (handler selector payload[3] == 0x12), once (or twice in a row when the knob is 2, for the busy path). Nothing else is sent. */
        static const uint8_t q[4] = { 0xa1, 0x00, 0x00, 0x12 };
        app.sl_sent++;
        app_frame(0x00, 0x10, q, 4, "syslog pull request (business 0x10, A1 00 00 12)");
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && app.dashupd && !app.du_sent && app.observe == 250) {
        /* Dashboard-update probe (emulator only, writes persistent state on the emulated flash): ONE launcher type 18
         * dashboard_update, value 0, data {"widgets":[1,2,6],"simple_mode":N}, N from OURS_AIR_APP_DASHUPD (0..2). Frame shape from
         * our static analysis (parser 0x106f0030, handler 0x1056ff80); wrapper `08 01 10 12 1a <len> JSON`, no 22 00 (as the request frames). */
        char js[200]; uint8_t b[220]; unsigned n = 0, jl;
        jl = (unsigned)snprintf(js, sizeof(js), "{\"cmd\":\"dashboard_update\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"{\\\"widgets\\\":[%s],\\\"simple_mode\\\":%d}\"}}", app.du_widgets, app.du_mode);
        if (jl > 127) {   /* a one-byte varint holds at most 127; snprintf also reports the untruncated length */
            app.du_sent = true;
            if (air_log) { fprintf(air_log, "# C> APP dashboard_update not sent: the JSON text is %u bytes (limit 127): the frame is too long, use a shorter OURS_AIR_APP_DASHW or a smaller OURS_AIR_APP_DASHUPD value\n", jl); }
            return;
        }
        b[n++] = 0x08; b[n++] = 0x01; b[n++] = 0x10; b[n++] = 0x12; b[n++] = 0x1a; b[n++] = (uint8_t)jl;
        memcpy(b + n, js, jl); n += jl;
        app.du_sent = true;
        app_frame(0x00, 0x0f, b, n, "dashboard_update (business 0x0f, launcher type 18, widgets [1,2,6], simple_mode per env)");
        app.observe++;
        return;
    }
    if (app.state == A_AUTHED && ++app.observe > 400) {
        app.state = A_DONE;
        if (air_log) { fprintf(air_log, "# C> APP observation after authentication ended (400 events); nothing further is sent\n"); }
    }
}
static void app_reset(void)
{
    memset(&app, 0, sizeof(app));
    app.enabled = getenv("OURS_AIR_APP") != NULL;
    app.ackprobe = getenv("OURS_AIR_APP_ACKPROBE") != NULL;
    app.bondq = getenv("OURS_AIR_APP_BONDQ") != NULL;
    app.createbond = getenv("OURS_AIR_APP_CREATEBOND") != NULL;
    app.synctime = getenv("OURS_AIR_APP_SYNCTIME") != NULL;
    app.reqgen = getenv("OURS_AIR_APP_REQGEN") != NULL;
    if (getenv("OURS_AIR_APP_SYSLOGREQ")) { app.slreq = (unsigned)atoi(getenv("OURS_AIR_APP_SYSLOGREQ")); if (app.slreq > 2) { app.slreq = 2; } }
    if (getenv("OURS_AIR_APP_DASHUPD")) { app.dashupd = true; app.du_mode = atoi(getenv("OURS_AIR_APP_DASHUPD")); snprintf(app.du_widgets, sizeof(app.du_widgets), "%s", getenv("OURS_AIR_APP_DASHW") ? getenv("OURS_AIR_APP_DASHW") : "1,2,6"); }
}

/* OURS_AIR_DROP=<n>: after n connection events the virtual central goes silent (no PDU at all), to exercise the stock
 * controller's link-loss path (supervision timeout) deterministically. The firmware-visible effect of a missed event
 * (event end with status 3, no RX entry, no TX retire) is a HARNESS ASSUMPTION. */
bool ours_air_silent(void)
{
    static long drop = -2;

    if (drop == -2) {
        const char *e = getenv("OURS_AIR_DROP");
        drop = e ? strtol(e, NULL, 0) : -1;
    }
    return drop >= 0 && cn.active && cn.events >= (unsigned)drop;
}

void ours_air_silent_event(int64_t now_ns)
{
    cn.events++;
    cn.last_ev_ns = now_ns;
    if (air_log && (cn.events % 20) == 0) {
        fprintf(air_log, "# ev %u t=%" PRId64 " SILENT (central not transmitting)\n", cn.events, now_ns);
    }
}

bool ours_air_conn_event(uint8_t *em, size_t sz, uint32_t et_off, unsigned idx, unsigned *ridx, int64_t anchor_ns,
                         uint32_t slot, uint32_t fine, int64_t now_ns)
{
    uint32_t e = et_off + 0x10 * idx, cs, a, d, hdr, len, pp;
    uint8_t pdu[3 + 40 + 4];   /* the longest queued PDU (40) plus the 4 MIC bytes that the HW-CCM model appends */
    unsigned llid, ch;

    if (!cn.active) {
        return false;
    }
    /* Everything below is read from exchange memory the guest firmware writes: nothing is trusted. A malformed entry is
     * rejected (the event is not run), never an abort and never an access outside em[0..sz). */
    if (idx > 15 || e < et_off || (uint64_t)e + 0x10 > sz) {
        return false;
    }
    cs = (uint32_t)rd16(em, e + 8) * 8;
    if ((uint64_t)cs + CS_STRIDE > sz) {
        static unsigned n_beyond;   /* a pointer outside the memory: say so for the first few events, then stay quiet */
        if (air_log && n_beyond++ < 4) {
            fprintf(air_log, "# P> connection CS pointer 0x%x is outside the exchange memory, event skipped\n", cs);
        }
        return false;
    }
    if ((rd16(em, cs) & 7) != 3) {
        return false;   /* not a connection structure (another format): not ours, no log line */
    }
    if (cs < CS_BASE || (cs - CS_BASE) % CS_STRIDE || (cs - CS_BASE) / CS_STRIDE >= CONN_SLOTS) {
        static unsigned n_grid;   /* first few events, then quiet: the guest can schedule such a structure for every event */
        if (air_log && n_grid++ < 4) {
            fprintf(air_log, "# P> connection CS at EM+0x%x is not a slot of the layout, event skipped\n", cs);
        }
        return false;
    }
    if (!cn.cs) {
        uint32_t aa = rd16(em, cs + 0x0e) | ((uint32_t)rd16(em, cs + 0x10) << 16);
        if (aa != 0x50829e1b) {
            return false; /* not our connection (the CS format 3 belongs to something else) */
        }
        cn.cs = cs;
        cn.a = (cs - CS_BASE) / CS_STRIDE;
        if (air_log) {
            fprintf(air_log, "# P> connection CS(a=%u) at EM+0x%x: AA 0x%08x CRCInit 0x%04x%04x chmap %04x%04x%04x hop/chsel word 0x%04x env-written fields as predicted\n",
                    cn.a, cs, aa, rd16(em, cs + 0x14), rd16(em, cs + 0x12), rd16(em, cs + 0x36), rd16(em, cs + 0x34),
                    rd16(em, cs + 0x32), rd16(em, cs + 0x18));
        }
    } else if (cs != cn.cs) {
        return false;
    }
    a = (cs - CS_BASE) / CS_STRIDE; /* validated above; recomputed each event, so state loaded from a snapshot cannot move it */
    cn.a = a;
    /* Channel: the firmware keeps the CSA#1 unmapped channel in CS+0x18 low byte (observed: it advances by hop x
     * elapsed intervals); with all 37 channels used that IS the data channel (Core spec Vol 6 Part B 4.5.8.2). */
    ch = rd16(em, cs + 0x18) & 0xff;
    cn.chan_last = ch;

    /* 1) peripheral transmits the next queued descriptor (hardware sets D+0 bit 15 after sending, inferred) */
    if (cn.txn > 1) {
        return false;
    }
    d = D_BASE + D_STRIDE * a + 0x10 * cn.txn;
    if ((uint64_t)d + 0x10 > sz) {
        if (air_log) {
            fprintf(air_log, "# P> TX descriptor 0x%x is outside the exchange memory, event skipped\n", d);
        }
        return false;
    }
    if (!(rd16(em, d) & 0x8000)) {
        hdr = rd16(em, d + 2);
        llid = hdr & 3;
        len = (hdr >> 8) & 0xff;
        pp = (uint32_t)rd16(em, d + 4) * 2;
        if (len <= 40 && (uint64_t)pp + len <= sz) {
            memcpy(pdu, em + pp, len);
            if (enc.keys_ok && (rd16(em, cs + 2) & 4) && llid != 1 && len >= 5) {
                /* the firmware's TX encrypt flag (CS+0x02 bit 2) is on: its header length includes the 4 MIC bytes and the buffer
                 * holds the plaintext; the real hardware would encrypt it. HARNESS ASSUMPTION model of that hardware: our CCM
                 * encrypts (peripheral->central, counter p2c), then our central decrypts it and checks the MIC. */
                uint8_t ct[44], back[44];
                unsigned plain = len - 4;
                ours_le_ccm_encrypt(enc.sk, enc.iv, enc.p2c_ctr, 0, (uint8_t)hdr, pdu, plain, ct);
                bool ok = ours_le_ccm_decrypt(enc.sk, enc.iv, enc.p2c_ctr, 0, (uint8_t)hdr, ct, plain, back) &&
                          !memcmp(back, pdu, plain);
                if (air_log) { fprintf(air_log, "# P> ENC HW-CCM tx counter %" PRIu64 " llid %u plain_len %u MIC %s\n", enc.p2c_ctr, llid, plain, ok ? "ok" : "BAD"); }
                enc.p2c_ctr++;
                len = plain;
            }
            clog("P>", now_ns, ch, llid == 3 ? "LL_CTRL" : "DATA", hdr, len, pdu);
            if (llid == 3) {
                central_answer(pdu, len, now_ns);
            } else if (llid == 2) {
                central_att(pdu, len);
            }
        } else if (air_log) {
            fprintf(air_log, "# P> TX descriptor with length %u or payload pointer 0x%x outside the limits, PDU dropped\n", len, pp);
        }
        /* Deliberate: a malformed descriptor is dropped but still marked as sent (as the hardware would have consumed it); leaving it
         * would repeat the same drop at every event and stall the queue behind it. */
        stw_le_p(em + d, rd16(em, d) | 0x8000);
        cn.txn ^= 1;
    }
    if (enc.check_keys) { /* cross-check the keys the FIRMWARE installed in the connection structure (static map: SK CS+0x3c..0x4b, IV CS+0x4c..0x53) */
        enc.check_keys = false;
        if (air_log) {
            bool skok = !memcmp(em + cs + 0x3c, enc.sk, 16), ivok = !memcmp(em + cs + 0x4c, enc.iv, 8);
            fprintf(air_log, "# P> ENC firmware key install check: SK in CS+0x3c %s our SK, IV in CS+0x4c %s our IV; CS+0x02=0x%04x; CS SK=",
                    skok ? "MATCHES" : "DIFFERS from", ivok ? "MATCHES" : "DIFFERS from", rd16(em, cs + 2));
            for (int i = 0; i < 16; i++) { fprintf(air_log, "%02x", em[cs + 0x3c + i]); }
            fprintf(air_log, " IV="); for (int i = 0; i < 8; i++) { fprintf(air_log, "%02x", em[cs + 0x4c + i]); }
            fprintf(air_log, "\n");
        }
    }
    gc_tick();
    enc_tick();
    smp_tick();
    app_tick();
    /* 2) the central's PDU for this event: queued answer or an empty PDU (first one carries the sync time) */
    {
        unsigned cllid = 1, clen = 0, hw;
        if (cn.qn) {
            cllid = cn.q[0].llid; clen = cn.q[0].len;
            memcpy(pdu, cn.q[0].data, clen);
            memmove(&cn.q[0], &cn.q[1], (cn.qn - 1) * sizeof(cn.q[0]));
            cn.qn--;
        }
        if (enc.keys_ok && cllid != 1 && clen > 0) {
            uint8_t ct[44];
            bool rxon = (rd16(em, cs + 2) & 2) != 0;
            if (air_log) { fprintf(air_log, "# C> ENC HW-CCM rx counter %" PRIu64 " llid %u plain_len %u firmware RX-decrypt flag (CS+0x02 bit1) %s\n", enc.c2p_ctr, cllid, clen, rxon ? "ON" : "off"); }
            if (rxon) {
                /* the firmware expects an encrypted packet: header length = payload + 4 (MIC), the buffer holds the decrypted
                 * payload. HARNESS ASSUMPTION model of the receiving hardware: encrypt with our CCM (central->peripheral,
                 * counter c2p) as on air, then hand over the decrypted payload plus the MIC. */
                ours_le_ccm_encrypt(enc.sk, enc.iv, enc.c2p_ctr, 1, (uint8_t)cllid, pdu, clen, ct);
                memcpy(pdu + clen, ct + clen, 4);
                clen += 4;
                enc.c2p_ctr++;
            }
        }
        hw = cllid | (cn.c_nesn << 2) | (cn.c_sn << 3);
        if (ring_put(em, sz, ridx, hw | (clen << 8), pdu, clen, ch << 8, slot, fine)) {
            if (clen) {
                clog("C>", anchor_ns, ch, cllid == 3 ? "LL_CTRL" : "DATA", hw, clen, pdu);
            }
            cn.c_sn ^= 1;
            cn.c_nesn ^= 1;
        }
    }
    cn.events++;
    cn.last_ev_ns = now_ns;
    if (air_log) {
        static int64_t prev_ns;   /* S5: NOT saved in a snapshot (diagnostic only: it feeds the gap_ms text of this '#' comment line and nothing else); the first '# ev' line after a load shows gap_ms against 0 */
        fprintf(air_log, "# ev %u t=%" PRId64 " anchor_k=%" PRId64 " gap_ms=%.2f ch=%u cs18=0x%04x cs02=0x%04x\n", cn.events,
                now_ns, cn.interval_ns > 0 ? (anchor_ns - cn.anchor0_ns) / cn.interval_ns : 0, (now_ns - prev_ns) / 1e6, ch, rd16(em, cs + 0x18),
                rd16(em, cs + 2));
        prev_ns = now_ns;
    }
    if (air_log && cn.events % 200 == 0) {
        fprintf(air_log, "# conn events=%u t=%" PRId64 " ns (anchor %" PRId64 ")\n", cn.events, now_ns, anchor_ns);
    }
    return true;
}

void ours_air_kick_note(const uint8_t *em, size_t sz, uint32_t et_off, unsigned idx, int64_t now_ns,
                        uint32_t now_slot, uint32_t now_fine)
{
    uint32_t e = et_off + 0x10 * idx, cs, eclk;
    int32_t d;

    if (!air_log || !cn.active || idx > 15 || e < et_off || (uint64_t)e + 0x10 > sz) {
        return;
    }
    cs = (uint32_t)rd16(em, e + 8) * 8;
    if ((uint64_t)cs + 0xb0 > sz) {
        return;
    }
    if ((rd16(em, cs) & 7) != 3 && !(cn.events < 3 && cn.kick_notes < 60 && (cn.kick_notes++, true))) {
        return;
    }
    eclk = rd16(em, e + 2) | ((uint32_t)(rd16(em, e + 4) & 0xfff) << 16);
    d = (int32_t)((eclk - now_slot) << 4) >> 4; /* signed 28-bit difference in 312.5 us slots */
    fprintf(air_log, "# kick ET[%u] fmt=%u cs=0x%x t=%" PRId64 " E+0 0x%04x E_clk 0x%07x E_fine %u E+a 0x%04x now_clk 0x%07x now_fine %u delta %d slots (%.1f ms)\n",
            idx, rd16(em, cs) & 7, cs, now_ns, rd16(em, e), eclk, rd16(em, e + 6), rd16(em, e + 0xa), now_slot, now_fine, d, d * 0.3125);
}

/* A snapshot is the user's own file, but a damaged one must not become an out-of-range index: clamp the counters that index buffers. */
static void air_clamp_loaded_state(void)
{
    if (cn.qn > G_N_ELEMENTS(cn.q)) { cn.qn = G_N_ELEMENTS(cn.q); }
    for (unsigned i = 0; i < G_N_ELEMENTS(cn.q); i++) {
        if (cn.q[i].len > sizeof(cn.q[i].data)) { cn.q[i].len = sizeof(cn.q[i].data); }
    }
    if (app.txlen > sizeof(app.tx)) { app.txlen = sizeof(app.tx); }
    if (app.txoff > app.txlen) { app.txoff = app.txlen; }
    if (app.rxlen > sizeof(app.rx)) { app.rxlen = sizeof(app.rx); }
    /* the key size is a loop bound in the STK derivation (16 - keysize octets are zeroed): never above 16 */
    if (smp.keysize > 16) { smp.keysize = 16; }
    /* the connection interval is a divisor and a multiplier of the anchor arithmetic: a value outside 0 .. 4 s (the Core
     * spec maximum is 3200 units of 1.25 ms) or an anchor outside 0 .. INT64_MAX/4 cannot come from our own CONNECT_IND.
     * The connection is then dropped (the central stops transmitting, as after a supervision timeout) and the interval set to a safe value. */
    if (cn.interval_ns < 0 || cn.interval_ns > 3200 * 1250000ll || (cn.active && cn.interval_ns == 0) ||
        cn.anchor0_ns < 0 || cn.anchor0_ns > INT64_MAX / 4) {   /* interval 0 with no connection is the state before any CONNECT_IND: left as it is */
        cn.active = false;
        cn.interval_ns = 24 * 1250000;
        if (cn.anchor0_ns < 0 || cn.anchor0_ns > INT64_MAX / 4) { cn.anchor0_ns = 0; }
    }
    /* the one text array of the saved state: always terminated (it is printed with %s) */
    app.du_widgets[sizeof(app.du_widgets) - 1] = 0;
}

/* S4 (EMU-ONLY): the virtual central's state is file-scope data; save it as one item (the log FILE and the heartbeat counters are not state). */
static void ours_air_s4_xfer(S4IO *io, void *opaque)
{
    s4_xfer(io, &air_state, sizeof(air_state));
    s4_xfer(io, &air_central_st, sizeof(air_central_st));
    s4_xfer(io, &air_pdus, sizeof(air_pdus));
    s4_xfer(io, &air_skipped, sizeof(air_skipped));
    s4_xfer(io, last_adva, sizeof(last_adva));
    s4_xfer(io, &last_txadd, sizeof(last_txadd));
    s4_xfer(io, &cn, sizeof(cn));
    s4_xfer(io, &smp, sizeof(smp));
    s4_xfer(io, &enc, sizeof(enc));
    s4_xfer(io, &gc, sizeof(gc));
    s4_xfer(io, &app, sizeof(app));
    air_clamp_loaded_state();
}

void ours_air_check_env(void)
{
}

void ours_air_s4_register(void)
{
    s4_register("ours-air", ours_air_s4_xfer, NULL);
}
