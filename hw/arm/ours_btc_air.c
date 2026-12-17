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
#include "ours_ota_core.h"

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
static bool ams_on(void);
static bool ams_att_request(const uint8_t *a, unsigned n);
static void ams_link_reset(void);
static void ams_tick(int64_t now_ns);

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

/* H110, link throughput knobs (all default off = the old behaviour):
 *   OURS_AIR_DLE=1   answer the glasses' LL_LENGTH_REQ with 251 octets / 2120 us both ways (Core spec Vol 6 Part B 2.4.2.21,
 *                    4.5.10; the old answer kept 27), and send our own data PDUs up to OURS_AIR_LLMAX payload octets
 *   OURS_AIR_LLMAX=n largest payload of a data PDU we send, 27..251 (default 247 with DLE so that payload + MIC <= 251)
 *   OURS_AIR_MTU=n   the client ATT MTU we ask for and answer with, 23..517 (default 23); our ATT writes carry MTU - 3 bytes
 * HARNESS ASSUMPTION (H110): the peripheral's RX buffers hold what it announced in its own LL_LENGTH_REQ. */
static unsigned air_env_u(const char *n, unsigned def, unsigned lo, unsigned hi)
{
    const char *e = getenv(n); unsigned long v;
    if (!e || !*e) { return def; }
    v = strtoul(e, NULL, 0);
    return v >= lo && v <= hi ? (unsigned)v : def;
}
static bool air_dle(void) { return air_env_u("OURS_AIR_DLE", 0, 0, 1) == 1; }
static unsigned air_client_mtu(void) { return air_env_u("OURS_AIR_MTU", 23, 23, 517); }
/* the payload limit of one data PDU we send: 27 until the length exchange was answered with DLE on */

/* data[255]: an LL data PDU payload of up to 251 octets (Data Length Extension) plus room for the 4 MIC octets. */
typedef struct { uint8_t llid, len, data[255]; } CPdu;

static struct {
    bool active, ended;
    unsigned a, adv_events, central_after, central_conn_adv;
    uint32_t cs;
    int64_t anchor0_ns, interval_ns, supervision_ns;
    unsigned txn;           /* next TX descriptor (0/1) the peripheral sends from */
    unsigned c_sn, c_nesn;  /* the central's own SN/NESN */
    uint32_t events;
    CPdu q[16];
    unsigned qn;
    unsigned chan_last, hop;
    unsigned kick_notes, attempts;
    int64_t connect_ns, last_ev_ns;
    bool dle; unsigned peer_maxrx;   /* OURS_AIR_DLE: the length exchange was answered with 251; the glasses' MaxRxOctets */
    unsigned att_mtu;                /* the ATT MTU in force (23 until an exchange) */
    uint8_t l2[600]; unsigned l2n;   /* L2CAP reassembly of the glasses' fragmented PDUs (start + continuation) */
} cn;

static unsigned air_llmax(void)
{
    unsigned m;
    if (!cn.dle) { return 27; }
    m = air_env_u("OURS_AIR_LLMAX", 247, 27, 251);
    return m < cn.peer_maxrx ? m : (cn.peer_maxrx >= 27 ? cn.peer_maxrx : 27);
}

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

/* OURS_AIR_CONNINT: the connection interval in 1.25 ms units, 6..24 (default 24). Waits counted in events grow with it. */
static unsigned conn_units(void)
{
    const char *e = getenv("OURS_AIR_CONNINT"); unsigned v = e ? strtoul(e, NULL, 0) : 24;
    return v >= 6 && v <= 24 ? v : 24;
}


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
    static int dmax = -2;   /* OURS_AIR_LOG_DATA_MAX=n: at most n payload bytes in hex per DATA line (default all) */
    if (dmax == -2) { const char *e = getenv("OURS_AIR_LOG_DATA_MAX"); dmax = e && *e ? atoi(e) : -1; }
    fprintf(air_log, "%u\t%" PRId64 "\t%u\t%u\t-\t-\t%s%s\t0x%02x\t-\t%u\t", air_pdus++, ns, cn.a, ch, dir, what, hdr, len);
    for (i = 0; i < len && (dmax < 0 || strcmp(what, "DATA") || i < (unsigned)dmax); i++) {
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
        qemu_log_mask(LOG_UNIMP, "ours-air: RX ring slot %u still full (firmware has not drained it); central PDU kept for the next event\n", *ridx);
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
    const unsigned winsize = 2, winoff = 1, interval = conn_units(), latency = 0, timeout = 200, hop = 9, sca = 0;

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
    cn.dle = false; cn.peer_maxrx = 27; cn.att_mtu = 23; cn.l2n = 0;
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
    if (len > 251) {
        if (air_log) { fprintf(air_log, "# C> HARNESS-ERROR PDU of %u octets not queued (limit 251)\n", len); }
        return;
    }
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
    /* data_paused: our STK LL_ENC_REQ is queued or sent and the encryption start is not over yet (no LL_START_ENC_RSP from the
     * peripheral, no reject). While it is set the central sends only Empty PDUs, LL_TERMINATE_IND and the PDUs the procedure needs
     * (LL_ENC_REQ, LL_START_ENC_RSP); every other queued PDU, data or LL control, waits in order. Core 7.0 Vol 6 Part B:
     *   5.1.3.1.1: "After these Data Physical Channel PDUs are acknowledged, until this procedure has completed or specifies
     *   otherwise, the Link Layer of the Central shall only send Empty PDUs, LL_TERMINATE_IND PDUs, and PDUs required by this
     *   procedure."
     *   5.1.3.1.3: "If, at any time during the procedure after the Peripheral has received the LL_ENC_REQ or LL_ENC_ECDH_REQ PDU or
     *   the Central has received the LL_ENC_RSP or LL_ENC_ECDH_RSP PDU, the Link Layer of the Central or the Peripheral receives an
     *   unexpected Data Physical Channel PDU from the peer Link Layer, then it shall immediately exit the Connection state, and shall
     *   transition to the Standby state. The Host shall be notified that the link has been disconnected with the error code
     *   Connection Terminated Due to MIC Failure (0x3D)."
     * The procedure has completed in the Central when it receives the peripheral's LL_START_ENC_RSP (5.1.3.1.3) or an
     * LL_REJECT_IND / LL_REJECT_EXT_IND (5.1.3.1.1, 5.1.3.1.3). HARNESS H118: a peripheral that follows 5.1.3.1.3 ends a link
     * with 0x3d when the central sends a data PDU in this window, so the central holds them. It sits in the padding before c2p_ctr,
     * so sizeof(enc) and the snapshot layout stay as they were; an older snapshot loads it as 0. */
    bool data_paused;
    uint64_t c2p_ctr, p2c_ctr;
} enc;
_Static_assert(sizeof(enc) == 72 && offsetof(__typeof__(enc), c2p_ctr) == 56, "enc layout is part of the S4 snapshot");
/* the PDUs our central may send while data_paused is set (Core 7.0 Vol 6 Part B 5.1.3.1.1): LL_TERMINATE_IND (0x02) and the
 * procedure's own LL_ENC_REQ (0x03) and LL_START_ENC_RSP (0x06); Empty PDUs are never queued */
static bool enc_pause_allows(const CPdu *q)
{
    return q->llid == 3 && q->len >= 1 && (q->data[0] == 0x02 || q->data[0] == 0x03 || q->data[0] == 0x06);
}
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
    case 0x14: /* LL_LENGTH_REQ -> LL_LENGTH_RSP (27/328/27/328; with OURS_AIR_DLE 251/2120/251/2120) */
        if (air_dle()) {
            uint8_t l[9] = { 0x15, 251, 0, 0x48, 0x08, 251, 0, 0x48, 0x08 };
            cn.peer_maxrx = len >= 3 ? (unsigned)(pl[1] | (pl[2] << 8)) : 27;
            cn.dle = true;
            central_queue(3, l, 9);
            if (air_log) { fprintf(air_log, "# C> LL_LENGTH_RSP 251/2120/251/2120 (OURS_AIR_DLE); the glasses' MaxRxOctets %u; our data PDUs now carry up to %u octets\n", cn.peer_maxrx, air_llmax()); }
        } else { uint8_t l[9] = { 0x15, 0x1b, 0, 0x48, 1, 0x1b, 0, 0x48, 1 }; central_queue(3, l, 9); }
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
        if (len >= 2 && pl[1] == 0x03) { enc.data_paused = false; }   /* our LL_ENC_REQ was rejected: the procedure is over */
        break;
    case 0x0d: /* LL_REJECT_IND: error code */
        enc_note("LL_REJECT_IND", pl, len, ns);
        enc.data_paused = false;   /* only the encryption start answers with LL_REJECT_IND */
        break;
    case 0x06: /* LL_START_ENC_RSP from the peripheral (arrives already decrypted by the model's HW CCM) */
        enc_note("LL_START_ENC_RSP (decrypted by the model, MIC ok)", pl, len, ns);
        if (enc.state == 4) { enc.state = 5; enc.data_paused = false; }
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

/* One ATT PDU on the fixed channel 4: L2CAP basic header, then start (LLID 2) and continuation (LLID 1) fragments of at most
 * air_llmax() octets (Core spec Vol 3 Part A 3.1, Vol 6 Part B 2.4). Up to the ATT MTU in force. */
static void att_send(const uint8_t *att, unsigned n)
{
    uint8_t b[4 + 517];
    unsigned mtu = cn.att_mtu ? cn.att_mtu : 23, lim = air_llmax(), off, first = 1;

    if (n > mtu || n > 517 || G_N_ELEMENTS(cn.q) - cn.qn < (4 + n + lim - 1) / lim) {
        if (air_log) { fprintf(air_log, "# C> HARNESS-ERROR ATT PDU of %u octets not sent (MTU %u, queue %u)\n", n, mtu, cn.qn); }
        return;
    }
    b[0] = n & 0xff; b[1] = n >> 8; b[2] = 4; b[3] = 0;
    memcpy(b + 4, att, n);
    for (off = 0; off < 4 + n; off += lim, first = 0) {
        unsigned c = 4 + n - off < lim ? 4 + n - off : lim;
        central_queue(first ? 2 : 1, b + off, c);
    }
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
        enc.data_paused = true;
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
    ams_link_reset();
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
    if (ams_on() && ams_att_request(pl + 4, l2len)) { /* OURS_AIR_AMS: the GATT server below answers the glasses' requests */
        return;
    }
    if (op == 0x02) { /* Exchange MTU Request -> Response, MTU 23 */
        unsigned cm = air_client_mtu(), sm = l2len >= 3 ? (unsigned)(pl[5] | (pl[6] << 8)) : 23;
        uint8_t m[7] = { 3, 0, 4, 0, 0x03, cm & 0xff, cm >> 8 };
        central_queue(2, m, 7);
        cn.att_mtu = (sm < cm ? sm : cm) < 23 ? 23 : (sm < cm ? sm : cm);
        if (air_log) { fprintf(air_log, "# C> ATT Exchange MTU Response to the glasses' request (their MTU %u, ours %u): ATT MTU %u\n", sm, cm, cn.att_mtu); }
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
    uint8_t tx[OTA_FRAME_MAX + 8]; unsigned txlen, txoff;   /* room for a whole OTA slice frame (H111) */
    bool ota_started;            /* OURS_AIR_OTA: the sender was told this connection is ready */
    uint8_t rx[16384]; unsigned rxlen;
    uint8_t P[6], G[6], R[4];
    bool have_g;
    unsigned wait, observe, settle;
    unsigned past;   /* connection events after observe has ended at 401, so that OURS_AIR_OTA_START can lie later (H111) */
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
    unsigned cm = air_client_mtu();
    cn.att_mtu = (mtu < cm ? mtu : cm) < 23 ? 23 : (mtu < cm ? mtu : cm);
    if (air_log) { fprintf(air_log, "# P> APP ATT Exchange MTU Response: server MTU %u (client %u, ATT MTU %u)\n", mtu, cm, cn.att_mtu); }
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
/* HARNESS H112 (default off): OURS_AIR_APP_SEND=<file>: ordinary app messages the virtual phone sends, once per run, in order.
 * One per line: <connection events after login> <business, hex> <frame flags, hex> <payload, hex>; '#' starts a comment. The login before it
 * is the same as always; nothing here answers or changes a check of the glasses. */
static struct { int st; unsigned n, next, ev; struct { unsigned ev, biz, fl, len; uint8_t pl[900]; } m[16]; } snd;
static bool app_send_on(void)
{
    if (!snd.st) {
        const char *e = getenv("OURS_AIR_APP_SEND"); FILE *f; char l[2000];
        snd.st = -1;
        if (!e || !*e) { return false; }
        if (!(f = fopen(e, "r"))) { fprintf(stderr, "ours-air: OURS_AIR_APP_SEND: cannot open the file\n"); exit(1); }
        while (fgets(l, sizeof(l), f)) {
            char hex[1900]; unsigned k = snd.n, hl;
            if (l[0] == '#' || l[0] == '\n') { continue; }
            if (k >= 16 || sscanf(l, "%u %x %x %1899s", &snd.m[k].ev, &snd.m[k].biz, &snd.m[k].fl, hex) != 4 || snd.m[k].biz > 255 || snd.m[k].fl > 1 ||
                (hl = strlen(hex)) % 2 || hl / 2 > sizeof(snd.m[k].pl) || strspn(hex, "0123456789abcdef") != hl || (k && snd.m[k].ev <= snd.m[k - 1].ev)) {
                fprintf(stderr, "ours-air: OURS_AIR_APP_SEND: bad line %u\n", k + 1); exit(1);
            }
            for (unsigned i = 0; i < hl / 2; i++) { unsigned b; sscanf(hex + 2 * i, "%2x", &b); snd.m[k].pl[i] = b; }
            snd.m[k].len = hl / 2; snd.n++;
        }
        fclose(f); snd.st = 1;
        fprintf(stderr, "ours-air: %u app messages to send after the login\n", snd.n);
    }
    return snd.st > 0;
}
/* queue one ordinary frame (type T, no address): AA55 L msgno T business payload CRC */
static void app_frame(uint8_t type, uint8_t business, const uint8_t *pl, unsigned n, const char *what)
{
    uint8_t *f = app.tx; uint16_t L = 4 + n, crc;
    if (app.txlen > app.txoff && (getenv("OURS_AIR_OTA") || app_send_on())) {   /* an OTA slice or a sent message is on its way: a reply the glasses pushed for (sync_time) is skipped, not fatal */
        if (air_log) { fprintf(air_log, "# C> APP %s not sent: the link is busy with an OTA frame (ev=%u)\n", what, cn.events); }
        return;
    }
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
/* ===================== OTA sender glue (env OURS_AIR_OTA=<package folder>, default off) =====================
 * HARNESS H111: the virtual phone sends a firmware package over business 0x09 the way the vendor's phone app does (ours_ota_core.h has
 * the protocol). It starts once per connection, after the app exchange (and, with OURS_AIR_SMP, the encryption) is done.
 *   OURS_AIR_OTA=DIR            DIR/OtaFileInfo.json is sent as the type 6 reply, unchanged; slices come from DIR/<Name>
 *   OURS_AIR_OTA_VERSION=TEXT   type 5 reply {"OtaVersion":TEXT} (required)
 *   OURS_AIR_OTA_SIZE=N         type 3 query {"OtaSize":N} (required; the package ZIP's byte count)
 *   OURS_AIR_OTA_MODE=N         type 4 query {"Mode":N} (default 2)
 *   OURS_AIR_OTA_QUERIES=1,3,4  the opening queries in order (types 1, 2, 3, 4, 11; default 1,3,4)
 *   OURS_AIR_OTA_START=N        connection events after the authentication before the first query (default 150)
 *   OURS_AIR_OTA_CUT=N          stop answering once N payload bytes were served (default 0 = never)
 *   OURS_AIR_OTA_AGAIN=ms       H113: from this virtual time on, send the package once more if the glasses then run another version
 *   OURS_AIR_OTA_LOG=FILE       one line per event, virtual ms first (also copied into the air log as "# OTA ...")
 *   OURS_AIR_OTA_SNAP_DIR=DIR   NAND snapshots (ours_nand_export): at the events goto-install, cut, error and post-query, and at the
 *   OURS_AIR_OTA_SNAP_AT=ms:name,...   virtual times listed (DIR/<name>.nand) */
void ours_nand_export(const char *path);
static OtaSender ota;
static int ota_st;              /* 0 unknown, 1 on, -1 off */
static FILE *ota_logf_fp;
static char ota_dir[512], ota_snapdir[512];
static QEMUTimer *ota_snap_timer;
static struct { int64_t ms; char name[48]; } ota_snaps[16];
static unsigned ota_nsnaps, ota_next_snap, ota_start_ev;
static int64_t ota_ms(void) { return qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL); }
static void ota_g_log(void *ctx, const char *line)
{
    (void)ctx;
    if (ota_logf_fp) { fprintf(ota_logf_fp, "%" PRId64 "\t%s\n", ota_ms(), line); fflush(ota_logf_fp); }
    if (air_log) { fprintf(air_log, "# OTA t=%" PRId64 "ms %s\n", ota_ms(), line); }
}
static void ota_snapshot(const char *name)
{
    char p[700];
    if (!ota_snapdir[0]) { return; }
    snprintf(p, sizeof(p), "%s/%s.nand", ota_snapdir, name);
    ours_nand_export(p);
    {
        char l[760]; snprintf(l, sizeof(l), "SNAP NAND exported: %s.nand", name); ota_g_log(NULL, l);
    }
}
static void ota_g_event(void *ctx, const char *what)
{
    char n[64]; (void)ctx;
    snprintf(n, sizeof(n), "%s-%06" PRId64, what, ota_ms());
    ota_snapshot(n);
}
static bool ota_g_send(void *ctx, const uint8_t *pl, unsigned n, const char *what)
{
    unsigned len;
    (void)ctx;
    if (app.txlen > app.txoff || cn.qn) { return false; }
    len = ota_frame(app.tx, sizeof(app.tx), app.msgno, 0x00, OTA_BUSINESS, pl, n);
    if (!len) { ota_g_log(NULL, "HARNESS-ERROR frame build failed"); return true; }
    app.txlen = len; app.txoff = 0; app.msgno++;
    app_log("C>", what, app.tx, len);
    return true;
}
static int ota_g_read(void *ctx, const char *name, uint64_t off, unsigned len, uint8_t *buf)
{
    char p[700]; FILE *f; int r = -1;
    (void)ctx;
    if (!ota_name_ok(name)) { return -1; }
    snprintf(p, sizeof(p), "%s/%s", ota_dir, name);
    f = fopen(p, "rb");
    if (f && !fseeko(f, (off_t)off, SEEK_SET) && fread(buf, 1, len, f) == len) { r = 0; }
    if (f) { fclose(f); }
    return r;
}
static void ota_snap_cb(void *opaque)
{
    (void)opaque;
    while (ota_next_snap < ota_nsnaps && ota_snaps[ota_next_snap].ms <= ota_ms()) { ota_snapshot(ota_snaps[ota_next_snap++].name); }
    if (ota_next_snap < ota_nsnaps) { timer_mod(ota_snap_timer, ota_snaps[ota_next_snap].ms); }
}
static bool ota_air_on(void)
{
    return ota_st > 0;
}
/* reads and checks every OURS_AIR_OTA_* variable once, at machine init; a bad value stops the run (exit 1) */
static void ota_air_init(void)
{
    const char *d = getenv("OURS_AIR_OTA"), *v;
    char err[200] = "", p[600]; FILE *f; long n; char *m;
    if (!d || !*d) { ota_st = -1; return; }
#define OTA_BAD(...) do { fprintf(stderr, "ours-air: OURS_AIR_OTA: " __VA_ARGS__); fprintf(stderr, "\n"); exit(1); } while (0)
    if (!getenv("OURS_AIR_APP")) { OTA_BAD("needs OURS_AIR_APP (the app client authenticates first)"); }
    snprintf(ota_dir, sizeof(ota_dir), "%s", d);
    snprintf(p, sizeof(p), "%s/OtaFileInfo.json", d);
    f = fopen(p, "rb");
    if (!f) { OTA_BAD("cannot read %s", p); }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 60000) { OTA_BAD("manifest size %ld out of range", n); }
    m = g_malloc(n); if (fread(m, 1, n, f) != (size_t)n) { OTA_BAD("short read of the manifest"); } fclose(f);
    v = getenv("OURS_AIR_OTA_VERSION"); if (!v || !*v || strlen(v) >= sizeof(ota.version) || strchr(v, '"') || strchr(v, '\\')) { OTA_BAD("OURS_AIR_OTA_VERSION missing or not a plain text"); }
    snprintf(ota.version, sizeof(ota.version), "%s", v);
    v = getenv("OURS_AIR_OTA_SIZE"); if (!v || !*v) { OTA_BAD("OURS_AIR_OTA_SIZE missing"); } ota.otasize = strtoull(v, NULL, 10);
    v = getenv("OURS_AIR_OTA_MODE"); ota.mode = v && *v ? atoi(v) : 2;
    v = getenv("OURS_AIR_OTA_QUERIES"); if (v && *v) { if (strlen(v) >= sizeof(ota.queries)) { OTA_BAD("OURS_AIR_OTA_QUERIES too long"); } snprintf(ota.queries, sizeof(ota.queries), "%s", v); }
    v = getenv("OURS_AIR_OTA_CUT"); ota.cut = v && *v ? strtoull(v, NULL, 10) : 0;
    v = getenv("OURS_AIR_OTA_AGAIN"); ota.again = v && *v ? strtoll(v, NULL, 10) : 0; if (ota.again < 0) { OTA_BAD("OURS_AIR_OTA_AGAIN is not a time in ms"); }
    v = getenv("OURS_AIR_OTA_START"); ota_start_ev = v && *v ? (unsigned)atoi(v) : 150;
    ota.ctx = NULL; ota.send = ota_g_send; ota.log = ota_g_log; ota.event = ota_g_event; ota.read = ota_g_read;
    if (ota_setup(&ota, m, (unsigned)n, err, sizeof(err))) { OTA_BAD("%s", err); }
    g_free(m);
    for (int i = 0; i < ota.nfiles; i++) {   /* every manifest file must be there with its manifest size */
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", d, ota.files[i].name);
        if (stat(p, &st) || (uint64_t)st.st_size != ota.files[i].size) { OTA_BAD("package file %s missing or not %" PRIu64 " bytes", ota.files[i].name, ota.files[i].size); }
    }
    v = getenv("OURS_AIR_OTA_LOG"); if (v && *v) { ota_logf_fp = fopen(v, "w"); if (!ota_logf_fp) { OTA_BAD("cannot write %s", v); } }
    v = getenv("OURS_AIR_OTA_SNAP_DIR"); if (v && *v) { snprintf(ota_snapdir, sizeof(ota_snapdir), "%s", v); }
    v = getenv("OURS_AIR_OTA_SNAP_AT");
    if (v && *v) {
        char *s = g_strdup(v), *save = NULL, *t;
        if (!ota_snapdir[0]) { OTA_BAD("OURS_AIR_OTA_SNAP_AT needs OURS_AIR_OTA_SNAP_DIR"); }
        for (t = strtok_r(s, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *c = strchr(t, ':'); int64_t ms; const char *nm;
            if (!c || ota_nsnaps >= G_N_ELEMENTS(ota_snaps)) { OTA_BAD("OURS_AIR_OTA_SNAP_AT entry '%s' (ms:name, at most 16)", t); }
            *c = 0; ms = strtoll(t, NULL, 10); nm = c + 1;
            if (ms <= 0 || !ota_name_ok(nm) || strlen(nm) >= sizeof(ota_snaps[0].name) || (ota_nsnaps && ms < ota_snaps[ota_nsnaps - 1].ms)) { OTA_BAD("OURS_AIR_OTA_SNAP_AT entry %" PRId64 ":%s (times ascending, plain names)", ms, nm); }
            ota_snaps[ota_nsnaps].ms = ms; snprintf(ota_snaps[ota_nsnaps].name, sizeof(ota_snaps[0].name), "%s", nm); ota_nsnaps++;
        }
        g_free(s);
        ota_snap_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, ota_snap_cb, NULL);
        timer_mod(ota_snap_timer, ota_snaps[0].ms);
    }
#undef OTA_BAD
    ota_st = 1;
    fprintf(stderr, "ours-air: OTA sender on (HARNESS H111): %d manifest files, version '%s', OtaSize %" PRIu64 ", Mode %d, queries %s, cut %" PRIu64 ", %u timed snapshots\n",
            ota.nfiles, ota.version, ota.otasize, ota.mode, ota.queries, ota.cut, ota_nsnaps);
    ota_g_log(NULL, "CONFIG sender armed");
}
static void ota_air_rx(const uint8_t *pl, unsigned n)
{
    ota_on_payload(&ota, pl, n, ota_ms());
}
static void ota_air_tick(void)
{
    ota_tick(&ota, ota_ms());
    /* ready = authenticated, the bond write and (with SMP) the encryption done, and the start delay over */
    if (app.state == A_DONE) { app.past++; }
    if (!app.ota_started && app.observe + app.past >= ota_start_ev && (!smp.enabled || enc.state >= 7 || smp.state == S_FAIL || app.observe >= 400)) {
        app.ota_started = true;
        ota_link_ready(&ota, ota_ms());
    }
    if (app.ota_started) { ota_again_tick(&ota, ota_ms()); }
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
                    app.state = A_AUTHED; app.observe = 0; app.past = 0;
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
    if (business == OTA_BUSINESS && ota_air_on()) { ota_air_rx(pl, pn); }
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
    if (!app.enabled || app.state == A_STOP || (app.state == A_DONE && !ota_air_on() && !app_send_on())) { return; }
    if (app.txlen > app.txoff) { /* next ATT Write Command chunk (<= 20 bytes at the default MTU 23) */
        if (!cn.qn) {
            uint8_t r[520]; unsigned w = (cn.att_mtu ? cn.att_mtu : 23) - 3, c = app.txlen - app.txoff;
            if (cn.dle && air_llmax() > 7 && w > air_llmax() - 7) { w = air_llmax() - 7; }   /* one write = one data PDU (L2CAP 4 + ATT 3 + value) */
            if (c > w) { c = w; }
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
        { const uint8_t rq[3] = { 0x02, air_client_mtu() & 0xff, air_client_mtu() >> 8 }; att_send(rq, 3);
          app_log("C>", air_client_mtu() == 23 ? "ATT Exchange MTU Request (client MTU 23)" : "ATT Exchange MTU Request (client MTU from OURS_AIR_MTU)", rq, 3); }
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
    if (app_send_on() && snd.next < snd.n && (app.state == A_AUTHED || app.state == A_DONE) && ++snd.ev >= snd.m[snd.next].ev && !cn.qn &&
        (!smp.enabled || enc.state >= 7 || smp.state == S_FAIL)) {
        char w[80]; unsigned k = snd.next++;
        snprintf(w, sizeof(w), "message %u of %u (business 0x%02x) t=%" PRId64 "ms", k + 1, snd.n, snd.m[k].biz, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
        app_frame(snd.m[k].fl, snd.m[k].biz, snd.m[k].pl, snd.m[k].len, w);
        return;
    }
    if (ota_air_on() && (app.state == A_AUTHED || app.state == A_DONE)) {
        ota_air_tick();
        if (app.txlen > app.txoff) { return; }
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

/* ===================== AMS peer: a minimal GATT server of the virtual central (env OURS_AIR_AMS=1, default off) =====================
 * HARNESS ASSUMPTION H109: the virtual central, which stands for the phone,
 * also offers Apple's Notification Center Service (ANCS) and Media Service (AMS) as a GATT server, so that the glasses' own GATT
 * client finds them. Sources: Apple's public specifications only (AMS Specification and Appendix, "Updated: 2014-09-17"; ANCS
 * Specification and Appendix, "Updated: 2014-10-20"; developer.apple.com library archive), for the UUIDs, properties, command and
 * attribute IDs, the Entity Update and Data Source formats and the 0xA0-0xA3 error codes; the ATT PDU layouts are the Core spec's
 * (Vol 3 Part F, inferred). Everything else is OURS and synthetic: the handle layout, the player, its tracks and names, every value,
 * and the choices the specifications leave open (each marked "model choice" below). No vendor material.
 * With OURS_AIR_AMS unset, empty or "0" nothing here runs: central_att keeps its error answers, nothing is queued or logged.
 *
 * Handles (ours): the GATT service 0x0001-0x0004 (Service Changed 0x0003 + CCCD 0x0004; Core spec Vol 3 Part G 7), offered so that a
 * client that searches for UUID 0x1801 before ANCS finds it (model choice: a phone offers it too);
 * ANCS 0x0020-0x0028 (Notification Source 0x22 + CCCD 0x23, Control Point 0x25, Data Source 0x27 + CCCD 0x28);
 * AMS 0x002f-0x0037 (Remote Command 0x31 + CCCD 0x32, Entity Update 0x34 + CCCD 0x35, Entity Attribute 0x37). The handle numbers are
 * our choice. The server's own PDUs are sized for an ATT MTU of 23 (also when OURS_AIR_MTU raises the MTU the central answers with),
 * so an Entity Update value carries at most 17 bytes and longer values go out cut, with EntityUpdateFlagTruncated.
 *
 * Environment (all read only when OURS_AIR_AMS is on; checked at machine init, a bad value stops the run with exit 1):
 *   OURS_AIR_AMS_ANCS=0             leave the ANCS service out (default: offered)
 *   OURS_AIR_AMS_TRACKS=t|a|b|s;... the player's tracks: title|artist|album|duration seconds (at most 8; default: four synthetic tracks)
 *   OURS_AIR_AMS_APP=<name>         the player's name (default EmuPlayer)
 *   OURS_AIR_AMS_RC_LIST=0,1,2,...  the supported RemoteCommandIDs (default 0,1,2,3,4; "-" = none)
 *   OURS_AIR_AMS_RC_ERR=c:hh,...    answer Remote Command c with ATT error 0xhh (failure tests)
 *   OURS_AIR_AMS_SCRIPT=ms:act[:arg],...  the "phone" side: at virtual ms (applied at the first connection event at or after it):
 *       play pause toggle next prev volup voldown  (as if done on the phone), track:<i> (0-based), app:<name>, title:<text>,
 *       rclist:<a/b/c> ("-" = none),
 *       add:<uid> mod:<uid> rem:<uid>  an ANCS notification with this NotificationUID is added, modified, removed (Notification Source;
 *       any number, also one used before: that is how the phone "numbers anew"; at most 16 live ones),
 *       ans:ok | ans:late/<ms> | ans:never | ans:half | ans:err  how Get Notification Attributes is answered from now on: at once, after
 *       <ms>, written but never answered, only the first Data Source piece, ATT error 0xA2. The values stay the phone's across reconnects; subscriptions do not. */
#define AMS_MTU 23
enum { U_ANCS, U_NS, U_CP, U_DS, U_AMS, U_RC, U_EU, U_EA, U_N };
static const char *const ams_uuid_str[U_N] = {
    "7905F431-B5CE-4E99-A40F-4B1E122D00D0", "9FBF120D-6301-42D9-8C58-25E699A21DBD", "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9",
    "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB", "89D3502B-0F36-433A-8EF4-C502AD55F8DC", "9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2",
    "2F7CABCE-808D-411F-9A0C-BB92BA96C102", "C6B2F38C-23AB-46D8-A6AB-A3A870BBD5D7" };
enum { K_SVC, K_DECL, K_VAL, K_CCCD };
/* uuid16 nonzero: a 16-bit UUID (the GATT service rows), else uuid indexes ams_uuid_str; vh_end: DECL value handle, SVC group end;
 * ancs: the row belongs to the ANCS service (left out with OURS_AIR_AMS_ANCS=0) */
typedef struct { uint16_t h; uint8_t kind, uuid, props; uint16_t vh_end, uuid16; uint8_t ancs; } AmsAttr;
enum { H_GATT = 0x01, H_SC = 0x03, H_SC_CCCD = 0x04, H_ANCS = 0x20, H_NS = 0x22, H_NS_CCCD = 0x23, H_CP = 0x25, H_DS = 0x27, H_DS_CCCD = 0x28,
       H_AMS = 0x2f, H_RC = 0x31, H_RC_CCCD = 0x32, H_EU = 0x34, H_EU_CCCD = 0x35, H_EA = 0x37 };
/* Properties (Core spec Vol 3 Part G 3.3.1.1, inferred): 0x02 read, 0x08 write, 0x10 notify. Remote Command "writeable, notifiable" and
 * Entity Update "writeable with response, notifiable" are both 0x18 here (model choice: no write-without-response bit). */
static const AmsAttr ams_tab[] = {
    { H_GATT, K_SVC, 0, 0, H_SC_CCCD, 0x1801, 0 },   /* Generic Attribute service, Service Changed: indicate (0x20), never sent here */
    { 0x02, K_DECL, 0, 0x20, H_SC, 0x2a05, 0 }, { H_SC, K_VAL, 0, 0x20, 0, 0x2a05, 0 }, { H_SC_CCCD, K_CCCD, 0, 0, 0, 0, 0 },
    { H_ANCS, K_SVC, U_ANCS, 0, H_DS_CCCD, 0, 1 },
    { 0x21, K_DECL, U_NS, 0x10, H_NS, 0, 1 }, { H_NS, K_VAL, U_NS, 0x10, 0, 0, 1 }, { H_NS_CCCD, K_CCCD, 0, 0, 0, 0, 1 },
    { 0x24, K_DECL, U_CP, 0x08, H_CP, 0, 1 }, { H_CP, K_VAL, U_CP, 0x08, 0, 0, 1 },
    { 0x26, K_DECL, U_DS, 0x10, H_DS, 0, 1 }, { H_DS, K_VAL, U_DS, 0x10, 0, 0, 1 }, { H_DS_CCCD, K_CCCD, 0, 0, 0, 0, 1 },
    { H_AMS, K_SVC, U_AMS, 0, H_EA, 0, 0 },
    { 0x30, K_DECL, U_RC, 0x18, H_RC, 0, 0 }, { H_RC, K_VAL, U_RC, 0x18, 0, 0, 0 }, { H_RC_CCCD, K_CCCD, 0, 0, 0, 0, 0 },
    { 0x33, K_DECL, U_EU, 0x18, H_EU, 0, 0 }, { H_EU, K_VAL, U_EU, 0x18, 0, 0, 0 }, { H_EU_CCCD, K_CCCD, 0, 0, 0, 0, 0 },
    { 0x36, K_DECL, U_EA, 0x0a, H_EA, 0, 0 }, { H_EA, K_VAL, U_EA, 0x0a, 0, 0, 0 },
};
#define AMS_NTAB ((unsigned)G_N_ELEMENTS(ams_tab))
enum { AMS_TRACKS = 8, AMS_TXT = 64, AMS_SCRIPT = 32, AMS_RCN = 16, AMS_SQ = 32 };
/* AMS entity and attribute IDs (AMS Appendix tables A-2, A-4, A-5, A-8): player 0 (name 0, playback info 1, volume 2), queue 1 (index 0,
 * count 1, shuffle 2, repeat 3), track 2 (artist 0, album 1, title 2, duration 3). The dirty bits below are ours: entity * 4 + attribute. */
enum { D_PNAME = 1u << 0, D_PINFO = 1u << 1, D_PVOL = 1u << 2, D_QIDX = 1u << 4, D_QCNT = 1u << 5, D_QSHUF = 1u << 6, D_QREP = 1u << 7,
       D_TRACK = 0xfu << 8, D_RCLIST = 1u << 12 };
static const uint8_t ams_attr_count[3] = { 3, 4, 4 };
typedef struct { int64_t t_ns; char act; int arg; char text[AMS_TXT]; } AmsEv;
typedef struct { char title[AMS_TXT], artist[AMS_TXT], album[AMS_TXT]; uint32_t dur_ms; } AmsTrack;
enum { ANT_N = 16, ANT_DS = 192 };   /* live notifications; longest attribute answer */
enum { ANS_OK, ANS_LATE, ANS_NEVER, ANS_HALF, ANS_ERR };
static int ams_st;   /* 0 unknown, 1 on, -1 off: from the environment, never from a snapshot */
static struct {
    bool inited, with_ancs, playing, announced;
    AmsTrack tr[AMS_TRACKS]; unsigned ntr, cur;
    char app[AMS_TXT];
    int64_t base_ms, t_base_ns;          /* elapsed = base_ms (+ virtual ms since t_base_ns while playing, rate 1.0), at most the duration */
    unsigned vol16, shuffle, repeat;     /* volume in 1/16 steps */
    uint8_t rc_list[AMS_RCN]; unsigned rc_n;
    uint8_t rc_err[256];                 /* 0 = accept, else the ATT error code to answer for that command */
    AmsEv ev[AMS_SCRIPT]; unsigned nev, next_ev;
    /* per link */
    uint16_t cccd_ns, cccd_ds, cccd_rc, cccd_eu, cccd_sc;
    uint8_t reg[3];                      /* registered attribute bits per entity (Entity Update writes) */
    uint8_t ea_ent, ea_attr; bool ea_set;
    uint8_t pw[128]; unsigned pwn; uint16_t pwh; uint8_t pw_err;   /* the prepared (long) write: one handle, offsets in order */
    CPdu sq[AMS_SQ]; unsigned sqn;       /* the server's PDUs waiting for room in the central's LL queue */
    unsigned requests, writes, notifies, rc_writes, rc_applied, sq_dropped;
    uint32_t nt_uid[ANT_N]; unsigned nt_n;                             /* the phone's notifications: kept across links, like the player */
    unsigned ans_mode; uint32_t ans_ms;
    uint8_t late[ANT_DS]; unsigned late_n; int64_t late_ns;            /* per link: one answer that waits; a newer one takes its place */
} ams;

/* one "# AMS ..." comment line in the air log */
#define ams_log(...) do { if (air_log) { fprintf(air_log, "# AMS "); fprintf(air_log, __VA_ARGS__); fprintf(air_log, "\n"); } } while (0)

static bool ams_on(void)
{
    if (!ams_st) {
        const char *v = getenv("OURS_AIR_AMS");
        ams_st = (v && *v && strcmp(v, "0")) ? 1 : -1;
    }
    return ams_st > 0;
}

static void ams_uuid_le(unsigned u, uint8_t le[16])
{
    const char *s = ams_uuid_str[u < U_N ? u : 0];
    uint8_t be[16]; unsigned k = 0;
    for (; *s && k < 32; s++) {
        int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : -1;
        if (d < 0) { continue; }
        if (k & 1) { be[k / 2] |= (uint8_t)d; } else { be[k / 2] = (uint8_t)(d << 4); }
        k++;
    }
    for (unsigned i = 0; i < 16; i++) { le[i] = be[15 - i]; }
}

/* the rows in handle order; the ANCS rows only while ANCS is offered */
static const AmsAttr *ams_next(const AmsAttr *a)
{
    for (a = a ? a + 1 : ams_tab; a < ams_tab + AMS_NTAB; a++) { if (!a->ancs || ams.with_ancs) { return a; } }
    return NULL;
}
#define AMS_EACH(a) for (const AmsAttr *a = ams_next(NULL); a; a = ams_next(a))
static const AmsAttr *ams_find(unsigned h)
{
    AMS_EACH(a) { if (a->h == h) { return a; } }
    return NULL;
}
/* the attribute's type: 16-bit (returned) or 128-bit (returns 0, *u = the UUID index) */
static unsigned ams_type16(const AmsAttr *a, unsigned *u)
{
    *u = a->uuid;
    return a->kind == K_SVC ? 0x2800 : a->kind == K_DECL ? 0x2803 : a->kind == K_CCCD ? 0x2902 : a->uuid16;
}
/* the UUID an attribute carries in its value (service) or names (declaration): 2 or 16 bytes, little-endian */
static unsigned ams_uuid_bytes(const AmsAttr *a, uint8_t o[16])
{
    if (a->uuid16) { o[0] = a->uuid16 & 0xff; o[1] = a->uuid16 >> 8; return 2; }
    ams_uuid_le(a->uuid, o);
    return 16;
}
static uint16_t *ams_cccd(unsigned h)
{
    return h == H_NS_CCCD ? &ams.cccd_ns : h == H_DS_CCCD ? &ams.cccd_ds : h == H_RC_CCCD ? &ams.cccd_rc : h == H_EU_CCCD ? &ams.cccd_eu :
           h == H_SC_CCCD ? &ams.cccd_sc : NULL;
}

static uint32_t ams_elapsed_ms(void)
{
    int64_t e = ams.base_ms;
    if (ams.playing) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (now > ams.t_base_ns) { e += (now - ams.t_base_ns) / 1000000; }
    }
    if (ams.ntr && e > (int64_t)ams.tr[ams.cur].dur_ms) { e = ams.tr[ams.cur].dur_ms; }
    return e < 0 ? 0 : (uint32_t)e;
}
static void ams_set_elapsed(int64_t ms)
{
    if (ams.ntr && ms > (int64_t)ams.tr[ams.cur].dur_ms) { ms = ams.tr[ams.cur].dur_ms; }
    ams.base_ms = ms < 0 ? 0 : ms;
    ams.t_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* The current value of one entity/attribute pair as its UTF-8 string (AMS Appendix A-4, A-5, A-8). Returns the length; 0 = empty. */
static unsigned ams_value(unsigned ent, unsigned attr, char *o, unsigned cap)
{
    const AmsTrack *t = ams.ntr ? &ams.tr[ams.cur] : NULL;
    int n = 0;
    if (ent == 0 && attr == 0) { n = snprintf(o, cap, "%s", ams.app); }
    else if (ent == 0 && attr == 1) {   /* "PlaybackState,PlaybackRate,ElapsedTime"; paused reports rate 0.0 (model choice) */
        uint32_t e = ams_elapsed_ms();
        n = snprintf(o, cap, "%u,%s,%u.%03u", ams.playing ? 1u : 0u, ams.playing ? "1.0" : "0.0", e / 1000, e % 1000);
    } else if (ent == 0 && attr == 2) { n = snprintf(o, cap, "%u.%04u", ams.vol16 / 16, (ams.vol16 % 16) * 625); }
    else if (ent == 1 && attr == 0) { n = snprintf(o, cap, "%u", ams.cur); }
    else if (ent == 1 && attr == 1) { n = snprintf(o, cap, "%u", ams.ntr); }
    else if (ent == 1 && attr == 2) { n = snprintf(o, cap, "%u", ams.shuffle); }
    else if (ent == 1 && attr == 3) { n = snprintf(o, cap, "%u", ams.repeat); }
    else if (ent == 2 && t && attr == 0) { n = snprintf(o, cap, "%s", t->artist); }
    else if (ent == 2 && t && attr == 1) { n = snprintf(o, cap, "%s", t->album); }
    else if (ent == 2 && t && attr == 2) { n = snprintf(o, cap, "%s", t->title); }
    else if (ent == 2 && t && attr == 3) { n = snprintf(o, cap, "%u.%03u", t->dur_ms / 1000, t->dur_ms % 1000); }
    if (n < 0) { n = 0; }
    return (unsigned)n < cap ? (unsigned)n : cap - 1;
}

/* ---- the server's output: responses go ahead of waiting notifications; ams_drain moves PDUs into the LL queue while it has room ---- */
static void ams_put(const uint8_t *att, unsigned n, bool front)
{
    CPdu p;
    if (n > AMS_MTU) { n = AMS_MTU; }
    p.llid = 2; p.len = (uint8_t)(4 + n);
    p.data[0] = n; p.data[1] = 0; p.data[2] = 4; p.data[3] = 0;
    memcpy(p.data + 4, att, n);
    if (ams.sqn >= AMS_SQ) {
        ams.sq_dropped++;
        ams_log("C> server queue full (%u): PDU dropped (opcode 0x%02x)", AMS_SQ, n ? att[0] : 0);
        return;
    }
    if (front) {
        memmove(&ams.sq[1], &ams.sq[0], ams.sqn * sizeof(ams.sq[0]));
        ams.sq[0] = p;
    } else {
        ams.sq[ams.sqn] = p;
    }
    ams.sqn++;
}
static void ams_drain(void)
{
    while (ams.sqn && cn.qn < G_N_ELEMENTS(cn.q) - 2) {   /* two LL slots stay free for the central's own client (SMP queues two at once) */
        central_queue(ams.sq[0].llid, ams.sq[0].data, ams.sq[0].len);
        memmove(&ams.sq[0], &ams.sq[1], (ams.sqn - 1) * sizeof(ams.sq[0]));
        ams.sqn--;
    }
}
static void ams_error(unsigned op, unsigned h, unsigned code)
{
    uint8_t r[5] = { 0x01, (uint8_t)op, h & 0xff, (h >> 8) & 0xff, (uint8_t)code };
    ams_put(r, 5, true);
    ams_log("C> Error Response: request 0x%02x handle 0x%04x error 0x%02x", op, h, code);
}
static void ams_notify(unsigned h, const uint8_t *v, unsigned vl)
{
    uint8_t r[AMS_MTU];
    if (vl > AMS_MTU - 3) { vl = AMS_MTU - 3; }
    r[0] = 0x1b; r[1] = h & 0xff; r[2] = h >> 8;
    memcpy(r + 3, v, vl);
    ams_put(r, 3 + vl, false);
    ams.notifies++;
}
/* one Entity Update notification: EntityID, AttributeID, EntityUpdateFlags, value (cut at a UTF-8 character boundary to fit, model choice) */
static void ams_eu_notify(unsigned ent, unsigned attr)
{
    char s[AMS_TXT + 16]; uint8_t v[AMS_MTU - 3];
    unsigned n = ams_value(ent, attr, s, sizeof(s)), room = sizeof(v) - 3, k = n;
    if (k > room) { k = room; while (k && ((uint8_t)s[k] & 0xc0) == 0x80) { k--; } }
    v[0] = ent; v[1] = attr; v[2] = k < n ? 1 : 0;   /* EntityUpdateFlagTruncated = 1 << 0 */
    memcpy(v + 3, s, k);
    ams_notify(H_EU, v, 3 + k);
    ams_log("C> notify Entity Update entity %u attr %u flags %u value \"%.*s\"%s", ent, attr, v[2], (int)k, s, k < n ? " (cut)" : "");
}
static void ams_rc_list_notify(void)
{
    if (!(ams.cccd_rc & 1)) { return; }
    ams_notify(H_RC, ams.rc_list, ams.rc_n);
    ams_log("C> notify Remote Command supported list (%u commands)", ams.rc_n);
}
/* notifications for every changed pair the glasses registered (track, then queue, then player: model choice), then the supported list */
static void ams_changed(unsigned dirty)
{
    if (ams.cccd_eu & 1) {
        for (unsigned e = 3; e-- > 0;) {
            for (unsigned a = 0; a < ams_attr_count[e]; a++) {
                if ((dirty >> (e * 4 + a)) & 1 && (ams.reg[e] >> a) & 1) { ams_eu_notify(e, a); }
            }
        }
    }
    if (dirty & D_RCLIST) { ams_rc_list_notify(); }
}
static void ams_state_log(const char *why)
{
    uint32_t e = ams_elapsed_ms();
    ams_log("state (%s): app \"%s\" track %u/%u \"%s\" %s elapsed %u.%03u s vol %u/16 shuffle %u repeat %u", why, ams.app, ams.cur, ams.ntr,
            ams.ntr ? ams.tr[ams.cur].title : "", ams.playing ? "playing" : "paused", e / 1000, e % 1000, ams.vol16, ams.shuffle, ams.repeat);
}

static const char *const ams_rc_name[14] = { "Play", "Pause", "TogglePlayPause", "NextTrack", "PreviousTrack", "VolumeUp", "VolumeDown",
    "AdvanceRepeatMode", "AdvanceShuffleMode", "SkipForward", "SkipBackward", "LikeTrack", "DislikeTrack", "BookmarkTrack" };
/* A player command (RemoteCommandID, AMS Appendix A-1), from the glasses or the script. The effects are the model's (the spec only says a
 * successful write was forwarded to the player): Previous within the first 3 s goes back a track, later it restarts the track; the skips
 * move 15 s; volume moves in 1/16 steps; like/dislike/bookmark change nothing. Returns the dirty bits. */
static unsigned ams_command(unsigned c)
{
    unsigned d = 0, e;
    switch (c) {
    case 0: if (!ams.playing) { ams_set_elapsed(ams_elapsed_ms()); ams.playing = true; d = D_PINFO; } break;
    case 1: if (ams.playing) { ams_set_elapsed(ams_elapsed_ms()); ams.playing = false; d = D_PINFO; } break;
    case 2: ams_set_elapsed(ams_elapsed_ms()); ams.playing = !ams.playing; d = D_PINFO; break;
    case 3: if (ams.ntr) { ams.cur = (ams.cur + 1) % ams.ntr; } ams_set_elapsed(0); d = D_TRACK | D_PINFO | D_QIDX; break;
    case 4:
        e = ams_elapsed_ms();
        if (e < 3000 && ams.ntr) { ams.cur = (ams.cur + ams.ntr - 1) % ams.ntr; d = D_TRACK | D_QIDX; }
        ams_set_elapsed(0); d |= D_PINFO;
        break;
    case 5: if (ams.vol16 < 16) { ams.vol16++; d = D_PVOL; } break;
    case 6: if (ams.vol16 > 0) { ams.vol16--; d = D_PVOL; } break;
    case 7: ams.repeat = (ams.repeat + 1) % 3; d = D_QREP; break;
    case 8: ams.shuffle = (ams.shuffle + 1) % 3; d = D_QSHUF; break;
    case 9: ams_set_elapsed((int64_t)ams_elapsed_ms() + 15000); d = D_PINFO; break;
    case 10: ams_set_elapsed((int64_t)ams_elapsed_ms() - 15000); d = D_PINFO; break;
    default: break;
    }
    return d;
}

/* ---- Remote Command write (AMS Specification "Remote Command"): one byte, RemoteCommandID ---- */
static unsigned ams_rc_write(const uint8_t *v, unsigned vl)
{
    unsigned c, d;
    bool listed = false;
    ams.rc_writes++;
    if (vl != 1) { ams_log("P> Remote Command write of %u bytes: 0xA1 Invalid Command", vl); return 0xa1; }
    c = v[0];
    if (ams.rc_err[c]) { ams_log("P> Remote Command 0x%02x: answered with the scripted error 0x%02x (OURS_AIR_AMS_RC_ERR)", c, ams.rc_err[c]); return ams.rc_err[c]; }
    if (c >= 14) { ams_log("P> Remote Command 0x%02x is a reserved ID: 0xA1 Invalid Command (model choice)", c); return 0xa1; }
    for (unsigned i = 0; i < ams.rc_n; i++) { if (ams.rc_list[i] == c) { listed = true; } }
    if (!listed) {   /* the spec gives no error for this; a successful write does not promise the player acted (model choice: accepted, no effect) */
        ams_log("P> Remote Command %u %s: not in the supported list, accepted and ignored", c, ams_rc_name[c]);
        return 0;
    }
    d = ams_command(c);
    ams.rc_applied++;
    ams_log("P> Remote Command %u %s: accepted", c, ams_rc_name[c]);
    ams_state_log("remote command");
    ams_changed(d);
    return 0;
}

/* ---- Entity Update write: EntityID then AttributeIDs; needs the Entity Update subscription first (0xA0); the MS then notifies the
 * current values of the registered pairs (AMS Specification "Entity Update"). A new write for an entity replaces its list (model choice). ---- */
static unsigned ams_eu_write(const uint8_t *v, unsigned vl)
{
    unsigned ent, mask = 0;
    if (!(ams.cccd_eu & 1)) { ams_log("P> Entity Update write before the Entity Update subscription: 0xA0 Invalid State"); return 0xa0; }
    if (vl < 2 || v[0] > 2) { ams_log("P> Entity Update write of %u bytes, entity %u: 0xA1 Invalid Command", vl, vl ? v[0] : 0); return 0xa1; }
    ent = v[0];
    for (unsigned i = 1; i < vl; i++) {
        if (v[i] >= ams_attr_count[ent]) { ams_log("P> Entity Update write: attribute %u of entity %u is reserved: 0xA1 Invalid Command", v[i], ent); return 0xa1; }
        mask |= 1u << v[i];
    }
    ams.reg[ent] = (uint8_t)mask;
    ams_log("P> Entity Update write: entity %u attributes 0x%x registered", ent, mask);
    for (unsigned i = 1; i < vl; i++) { ams_eu_notify(ent, v[i]); }   /* the initial values, in the order written */
    return 0;
}

static unsigned ams_ea_write(const uint8_t *v, unsigned vl)
{
    if (!(ams.cccd_eu & 1)) { ams_log("P> Entity Attribute write before the Entity Update subscription: 0xA0 Invalid State"); return 0xa0; }
    if (vl != 2 || v[0] > 2 || v[1] >= ams_attr_count[v[0]]) { ams_log("P> Entity Attribute write of %u bytes: 0xA1 Invalid Command", vl); return 0xa1; }
    ams.ea_ent = v[0]; ams.ea_attr = v[1]; ams.ea_set = true;
    ams_log("P> Entity Attribute write: entity %u attribute %u selected", v[0], v[1]);
    return 0;
}

/* ---- the phone's notifications (script add, mod, rem, ans; model choice: one made-up app, texts made from the number) ---- */
static int ant_find(uint32_t uid) { for (unsigned i = 0; i < ams.nt_n && i < ANT_N; i++) { if (ams.nt_uid[i] == uid) { return (int)i; } } return -1; }
/* one Notification Source event: EventID, EventFlags, CategoryID (4 = Social), CategoryCount, NotificationUID */
static void ant_event(unsigned id, unsigned flags, uint32_t uid)
{
    uint8_t v[8] = { (uint8_t)id, (uint8_t)flags, 4, (uint8_t)(ams.nt_n > 255 ? 255 : ams.nt_n), uid & 0xff, (uid >> 8) & 0xff, (uid >> 16) & 0xff, uid >> 24 };
    if (!(ams.cccd_ns & 1)) { ams_log("C> ANCS event %u for UID %u not sent: Notification Source not subscribed", id, uid); return; }
    ams_notify(H_NS, v, 8);
    ams_log("C> notify ANCS %s flags 0x%02x UID %u", id == 0 ? "Added" : id == 1 ? "Modified" : "Removed", flags, uid);
}
static void ant_script(char act, uint32_t uid)
{
    int i = ant_find(uid);
    if (ams.nt_n > ANT_N) { ams.nt_n = ANT_N; }
    if (act == '+') { if (i < 0 && ams.nt_n < ANT_N) { ams.nt_uid[ams.nt_n++] = uid; } ant_event(0, 0, uid); }
    else if (act == '~') { ant_event(1, 0, uid); }
    else { if (i >= 0) { ams.nt_n--; ams.nt_uid[i] = ams.nt_uid[ams.nt_n]; } ant_event(2, 0, uid); }   /* also for a number that is not live: the glasses' side is what is tested */
}
static void ant_ds(const uint8_t *d, unsigned n)   /* in pieces of at most MTU-3 bytes */
{
    if (!(ams.cccd_ds & 1)) { ams_log("C> Data Source answer not sent: not subscribed"); return; }
    for (unsigned o = 0; o < n; o += AMS_MTU - 3) { ams_notify(H_DS, d + o, n - o < AMS_MTU - 3 ? n - o : AMS_MTU - 3); }
}
/* Get Notification Attributes: CommandID 0, UID, then attribute IDs (1, 2 and 3 with a 2-byte maximum length). Answer: CommandID, UID, then
 * ID, length, value in the order asked for. Returns the ATT error, 0 = accepted. */
static unsigned ant_get(const uint8_t *v, unsigned vl)
{
    static const char *const val[8] = { "com.example.chat", NULL, "", "Short test text.", "16", "20000101T120000", "", "" };
    uint32_t uid = (uint32_t)v[1] | (uint32_t)v[2] << 8 | (uint32_t)v[3] << 16 | (uint32_t)v[4] << 24;
    uint8_t d[ANT_DS]; unsigned n = 5; char title[24];
    memcpy(d, v, 5);
    for (unsigned i = 5; i < vl; ) {
        unsigned id = v[i++], cap = 0xffff, l; const char *s;
        if (id > 7) { ams_log("P> ANCS Get Notification Attributes UID %u: attribute %u unknown: 0xA2", uid, id); return 0xa2; }
        if (id >= 1 && id <= 3) { if (i + 2 > vl) { return 0xa1; } cap = (unsigned)v[i] | (unsigned)v[i + 1] << 8; i += 2; }
        if (id == 1) { snprintf(title, sizeof(title), "Phone note %u", uid); s = title; } else { s = val[id]; }
        l = (unsigned)strlen(s); if (l > cap) { l = cap; }
        if (n + 3 + l > sizeof(d)) { return 0xa2; }
        d[n++] = (uint8_t)id; d[n++] = l & 0xff; d[n++] = l >> 8; memcpy(d + n, s, l); n += l;
    }
    ams_log("P> ANCS Get Notification Attributes UID %u: answer %s, %u bytes", uid, ams.ans_mode == ANS_OK ? "at once" : ams.ans_mode == ANS_LATE ? "late" :
            ams.ans_mode == ANS_NEVER ? "never" : ams.ans_mode == ANS_HALF ? "cut after the first piece" : "error 0xA2", n);
    switch (ams.ans_mode) {
    case ANS_OK: ant_ds(d, n); break;
    case ANS_LATE: memcpy(ams.late, d, n); ams.late_n = n; ams.late_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)ams.ans_ms * 1000000; break;
    case ANS_HALF: ant_ds(d, n < AMS_MTU - 3 ? n : AMS_MTU - 3); break;
    case ANS_ERR: return 0xa2;
    default: break;
    }
    return 0;
}

/* ---- ANCS Control Point (ANCS Specification "Control Point"): the model has no iOS notifications, so a notification UID never refers
 * to an existing object (0xA2); Get App Attributes answers on the Data Source with every requested attribute empty (length 0). ---- */
static unsigned ams_cp_write(const uint8_t *v, unsigned vl)
{
    const uint8_t *nul;
    uint8_t ds[AMS_TXT + 2 + 3 * 8];
    unsigned n, na;
    if (!vl) { ams_log("P> ANCS Control Point: empty write: 0xA1 Invalid command"); return 0xa1; }
    switch (v[0]) {
    case 0: case 2:
        if (vl < (v[0] ? 6u : 5u)) { ams_log("P> ANCS Control Point command %u of %u bytes: 0xA1 Invalid command", v[0], vl); return 0xa1; }
        if (!v[0] && ant_find((uint32_t)v[1] | (uint32_t)v[2] << 8 | (uint32_t)v[3] << 16 | (uint32_t)v[4] << 24) >= 0) { return ant_get(v, vl); }
        ams_log("P> ANCS Control Point command %u for notification UID 0x%08x: 0xA2 Invalid parameter (no such notification)",
                v[0], (unsigned)v[1] | (unsigned)v[2] << 8 | (unsigned)v[3] << 16 | (unsigned)v[4] << 24);
        return 0xa2;
    case 1:
        nul = memchr(v + 1, 0, vl - 1);
        if (!nul) { ams_log("P> ANCS Get App Attributes without a NULL-terminated AppIdentifier: 0xA1 Invalid command"); return 0xa1; }
        n = (unsigned)(nul - v);   /* CommandID + AppIdentifier, without the NUL */
        na = vl - n - 1;
        if (n > AMS_TXT || na > 8) { ams_log("P> ANCS Get App Attributes: identifier of %u bytes or %u attributes, more than the model takes: 0xA1", n - 1, na); return 0xa1; }
        memcpy(ds, v, n + 1);
        for (unsigned i = 0; i < na; i++) { ds[n + 1 + 3 * i] = v[n + 1 + i]; ds[n + 2 + 3 * i] = 0; ds[n + 3 + 3 * i] = 0; }
        ams_log("P> ANCS Get App Attributes \"%.*s\", %u attributes: accepted; Data Source answer with every attribute empty%s", (int)(n - 1), (const char *)v + 1, na,
                (ams.cccd_ds & 1) ? "" : " (not sent: Data Source not subscribed)");
        if (ams.cccd_ds & 1) {   /* split into notifications of at most MTU-3 bytes (the spec: fragments when larger than the MTU) */
            unsigned tot = n + 1 + 3 * na;
            for (unsigned o = 0; o < tot; o += AMS_MTU - 3) {
                ams_notify(H_DS, ds + o, tot - o < AMS_MTU - 3 ? tot - o : AMS_MTU - 3);
            }
        }
        return 0;
    default:
        ams_log("P> ANCS Control Point command %u: 0xA0 Unknown command", v[0]);
        return 0xa0;
    }
}

/* a write (Request or Command) to handle h: 0 or the ATT error code */
static unsigned ams_write(unsigned h, const uint8_t *v, unsigned vl)
{
    const AmsAttr *a = ams_find(h);
    uint16_t *c;
    ams.writes++;
    if (!a) { return 0x01; }
    if (a->kind == K_CCCD && (c = ams_cccd(h))) {
        uint16_t old = *c;
        if (vl != 2) { return 0x0d; }
        *c = lduw_le_p(v);
        ams_log("P> CCCD 0x%04x = 0x%04x (%s)", h, *c, h == H_NS_CCCD ? "ANCS Notification Source" : h == H_DS_CCCD ? "ANCS Data Source" :
                h == H_RC_CCCD ? "AMS Remote Command" : h == H_EU_CCCD ? "AMS Entity Update" : "GATT Service Changed");
        if (h == H_NS_CCCD && (*c & 1) && !(old & 1)) {
            ams_log("C> ANCS session starts; %u live notifications", ams.nt_n);
            for (unsigned i = 0; i < ams.nt_n && i < ANT_N; i++) { ant_event(0, 0x04, ams.nt_uid[i]); }   /* EventFlagPreExisting */
        }
        if (h == H_RC_CCCD && (*c & 1) && !(old & 1)) { ams_rc_list_notify(); }   /* model choice: the list on subscribe (the spec: on change) */
        if (h == H_EU_CCCD && !(*c & 1)) { memset(ams.reg, 0, sizeof(ams.reg)); ams.ea_set = false; }
        return 0;
    }
    if (a->kind == K_VAL && h == H_RC) { return ams_rc_write(v, vl); }
    if (a->kind == K_VAL && h == H_EU) { return ams_eu_write(v, vl); }
    if (a->kind == K_VAL && h == H_EA) { return ams_ea_write(v, vl); }
    if (a->kind == K_VAL && h == H_CP) { return ams_cp_write(v, vl); }
    return 0x03;
}

/* an attribute's value for reads: its length, or minus the ATT error */
static int ams_read_value(const AmsAttr *a, uint8_t *o, unsigned cap)
{
    uint16_t *c;
    if (cap < 19) { return -0x0e; }
    if (a->kind == K_SVC) { return (int)ams_uuid_bytes(a, o); }
    if (a->kind == K_DECL) { o[0] = a->props; o[1] = a->vh_end & 0xff; o[2] = a->vh_end >> 8; return 3 + (int)ams_uuid_bytes(a, o + 3); }
    if (a->kind == K_CCCD && (c = ams_cccd(a->h))) { o[0] = *c & 0xff; o[1] = *c >> 8; return 2; }
    if (a->kind == K_VAL && a->h == H_EA) {   /* the selected pair's whole value (AMS "Entity Attribute") */
        char s[AMS_TXT + 16]; unsigned n;
        if (!(ams.cccd_eu & 1)) { return -0xa0; }
        if (!ams.ea_set) { return -0xa2; }
        n = ams_value(ams.ea_ent, ams.ea_attr, s, sizeof(s));
        if (!n) { return -0xa2; }
        if (n > cap) { n = cap; }
        memcpy(o, s, n);
        return (int)n;
    }
    return -0x02;
}

static bool ams_range(const uint8_t *a, unsigned *s, unsigned *e)
{
    *s = lduw_le_p(a + 1); *e = lduw_le_p(a + 3);
    if (!*s || *s > *e) { ams_error(a[0], *s, 0x01); return false; }
    return true;
}

/* One ATT request from the glasses' GATT client (a = opcode first, n bytes). True when handled here. */
static bool ams_att_request(const uint8_t *a, unsigned n)
{
    uint8_t r[AMS_MTU], v[AMS_TXT + 16];
    unsigned op = a[0], s, e, o = 2, el = 0, h, u, t16, want16 = 0, err;
    const AmsAttr *x;
    int vl;
    bool want128 = false;
    uint8_t want_uuid[16];

    if (op != 0x04 && op != 0x06 && op != 0x08 && op != 0x0a && op != 0x0c && op != 0x0e && op != 0x10 && op != 0x12 &&
        op != 0x16 && op != 0x18 && op != 0x20 && op != 0x52) {
        return false;   /* MTU (0x02) and everything else: the central's existing answers */
    }
    if (!ams.inited) { return false; }
    ams.requests++;
    switch (op) {
    case 0x10: case 0x08:   /* Read By Group Type / Read By Type: start, end, type (2 or 16 bytes) */
        if (n != 7 && n != 21) { ams_error(op, 0, 0x04); return true; }
        if (!ams_range(a, &s, &e)) { return true; }
        if (n == 7) { want16 = lduw_le_p(a + 5); } else { want128 = true; memcpy(want_uuid, a + 5, 16); }
        if (op == 0x10 && !(want16 == 0x2800 || want16 == 0x2801)) { ams_error(op, s, 0x10); return true; }
        r[0] = op + 1;
        for (x = ams_next(NULL); x; x = ams_next(x)) {
            uint8_t u128[16];
            if (x->h < s || x->h > e) { continue; }
            t16 = ams_type16(x, &u);
            if (want128) {
                if (t16) { continue; }
                ams_uuid_le(u, u128);
                if (memcmp(u128, want_uuid, 16)) { continue; }
            } else if (t16 != want16) { continue; }
            vl = ams_read_value(x, v, sizeof(v));
            if (vl < 0) { if (o == 2) { ams_error(op, x->h, (unsigned)-vl); return true; } break; }
            if (vl > AMS_MTU - (op == 0x10 ? 6 : 4)) { vl = AMS_MTU - (op == 0x10 ? 6 : 4); }
            h = (unsigned)vl + (op == 0x10 ? 4 : 2);
            if (!el) { el = h; } else if (h != el) { break; }
            if (o + el > AMS_MTU) { break; }
            r[o] = x->h & 0xff; r[o + 1] = x->h >> 8;
            if (op == 0x10) { r[o + 2] = x->vh_end & 0xff; r[o + 3] = x->vh_end >> 8; memcpy(r + o + 4, v, vl); }
            else { memcpy(r + o + 2, v, vl); }
            o += el;
        }
        if (o == 2) { ams_error(op, s, 0x0a); return true; }
        r[1] = el;
        ams_put(r, o, true);
        ams_log("C> %s 0x%04x-0x%04x type %s: %u bytes", op == 0x10 ? "Read By Group Type" : "Read By Type", s, e,
                want128 ? "128-bit" : (want16 == 0x2800 ? "2800" : want16 == 0x2803 ? "2803" : "other16"), o);
        return true;
    case 0x04:   /* Find Information: start, end */
        if (n != 5) { ams_error(op, 0, 0x04); return true; }
        if (!ams_range(a, &s, &e)) { return true; }
        r[0] = 0x05;
        for (x = ams_next(NULL); x; x = ams_next(x)) {
            unsigned fmt;
            if (x->h < s || x->h > e) { continue; }
            t16 = ams_type16(x, &u);
            fmt = t16 ? 1 : 2;
            if (!el) { el = fmt; } else if (fmt != el) { break; }
            if (o + (fmt == 1 ? 4 : 18) > AMS_MTU) { break; }
            r[o] = x->h & 0xff; r[o + 1] = x->h >> 8;
            if (fmt == 1) { r[o + 2] = t16 & 0xff; r[o + 3] = t16 >> 8; o += 4; } else { ams_uuid_le(u, r + o + 2); o += 18; }
        }
        if (o == 2) { ams_error(op, s, 0x0a); return true; }
        r[1] = el;
        ams_put(r, o, true);
        ams_log("C> Find Information 0x%04x-0x%04x: format %u, %u bytes", s, e, el, o);
        return true;
    case 0x06:   /* Find By Type Value: start, end, type, value; only primary services are searched */
        if (n < 7) { ams_error(op, 0, 0x04); return true; }
        if (!ams_range(a, &s, &e)) { return true; }
        r[0] = 0x07; o = 1;
        if (lduw_le_p(a + 5) == 0x2800 && (n == 7 + 16 || n == 7 + 2)) {
            for (x = ams_next(NULL); x; x = ams_next(x)) {
                uint8_t ub[16];
                if (x->kind != K_SVC || x->h < s || x->h > e) { continue; }
                if (ams_uuid_bytes(x, ub) != n - 7 || memcmp(ub, a + 7, n - 7) || o + 4 > AMS_MTU) { continue; }
                r[o] = x->h & 0xff; r[o + 1] = x->h >> 8; r[o + 2] = x->vh_end & 0xff; r[o + 3] = x->vh_end >> 8; o += 4;
            }
        }
        if (o == 1) { ams_error(op, s, 0x0a); return true; }
        ams_put(r, o, true);
        ams_log("C> Find By Type Value 0x%04x-0x%04x: %u services", s, e, (o - 1) / 4);
        return true;
    case 0x0a: case 0x0c:   /* Read / Read Blob */
        if (n != (op == 0x0a ? 3u : 5u)) { ams_error(op, 0, 0x04); return true; }
        h = lduw_le_p(a + 1);
        x = ams_find(h);
        if (!x) { ams_error(op, h, 0x01); return true; }
        vl = ams_read_value(x, v, sizeof(v));
        if (vl < 0) { ams_error(op, h, (unsigned)-vl); return true; }
        s = op == 0x0c ? lduw_le_p(a + 3) : 0;
        if (s > (unsigned)vl) { ams_error(op, h, 0x07); return true; }
        r[0] = op + 1;
        o = (unsigned)vl - s > AMS_MTU - 1 ? AMS_MTU - 1 : (unsigned)vl - s;
        memcpy(r + 1, v + s, o);
        ams_put(r, 1 + o, true);
        ams_log("C> %s 0x%04x offset %u: %u bytes", op == 0x0a ? "Read" : "Read Blob", h, s, o);
        return true;
    case 0x12: case 0x52:   /* Write Request / Write Command: handle, value */
        if (n < 3) { if (op == 0x12) { ams_error(op, 0, 0x04); } return true; }
        h = lduw_le_p(a + 1);
        err = ams_write(h, a + 3, n - 3);
        if (op == 0x52) {
            if (err) { ams_log("P> Write Command to 0x%04x refused (0x%02x), no answer", h, err); }
            return true;
        }
        if (err) { ams_error(op, h, err); return true; }
        r[0] = 0x13;
        ams_put(r, 1, true);
        ams_log("C> Write Response 0x%04x", h);
        return true;
    case 0x16:   /* Prepare Write: handle, offset, part. Queued here and written at Execute Write (a client writes the ANCS
                  * Control Point this way when a command is longer than MTU-3). One handle per queue, parts in offset order (model choice). */
        if (n < 5) { ams_error(op, 0, 0x04); return true; }
        h = lduw_le_p(a + 1); s = lduw_le_p(a + 3);
        x = ams_find(h);
        if (!x) { ams_error(op, h, 0x01); return true; }
        if (x->kind != K_VAL || !(x->props & 0x08)) { ams_error(op, h, 0x03); return true; }
        if ((ams.pwn && h != ams.pwh) || ams.pwn + (n - 5) > sizeof(ams.pw)) { ams_error(op, h, 0x09); return true; }
        if (s != ams.pwn && !ams.pw_err) { ams.pw_err = 0x07; }   /* reported at Execute Write, with the handle */
        if (!ams.pwn) { ams.pwh = h; }
        memcpy(ams.pw + ams.pwn, a + 5, n - 5); ams.pwn += n - 5;
        memcpy(r, a, n > AMS_MTU ? AMS_MTU : n); r[0] = 0x17;
        ams_put(r, n > AMS_MTU ? AMS_MTU : n, true);
        ams_log("C> Prepare Write Response 0x%04x offset %u, %u bytes queued", h, s, ams.pwn);
        return true;
    case 0x18:   /* Execute Write: flags 1 writes the queue, 0 cancels it */
        if (n != 2) { ams_error(op, 0, 0x04); return true; }
        h = ams.pwh;
        err = 0;
        if (a[1] == 0x01 && ams.pwn) {
            err = ams.pw_err ? ams.pw_err : ams_write(h, ams.pw, ams.pwn);
            ams_log("P> Execute Write 0x%04x, %u bytes: %s", h, ams.pwn, err ? "refused" : "written");
        } else if (a[1] > 0x01) {
            err = 0x04;
        }
        ams.pwn = 0; ams.pwh = 0; ams.pw_err = 0;
        if (err) { ams_error(op, h, err); return true; }
        r[0] = 0x19;
        ams_put(r, 1, true);
        ams_log("C> Execute Write Response");
        return true;
    default:   /* Read Multiple, Read Multiple Variable */
        ams_error(op, n >= 3 ? lduw_le_p(a + 1) : 0, 0x06);
        return true;
    }
}

/* ---- the script, the tracks and the switches (parsed at machine init; also by the host test) ---- */
static bool ams_parse_list(const char *s, uint8_t *list, unsigned *n, char sep)
{
    *n = 0;
    if (!strcmp(s, "-")) { return true; }
    while (*s) {
        char *end; unsigned long c = strtoul(s, &end, 10);
        if (end == s || c > 255 || *n >= AMS_RCN) { return false; }
        list[(*n)++] = (uint8_t)c;
        s = end;
        if (*s == sep) { s++; if (!*s) { return false; } } else if (*s) { return false; }
    }
    return true;
}
static bool ams_parse_tracks(const char *s)
{
    char buf[1024], *save = NULL, *t;
    if (strlen(s) >= sizeof(buf)) { return false; }
    snprintf(buf, sizeof(buf), "%s", s);
    ams.ntr = 0;
    for (t = strtok_r(buf, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *f[4], *save2 = NULL, *p; unsigned k = 0; double d; char *end;
        for (p = strtok_r(t, "|", &save2); p && k < 4; p = strtok_r(NULL, "|", &save2)) { f[k++] = p; }
        if (k != 4 || p || ams.ntr >= AMS_TRACKS) { return false; }
        for (k = 0; k < 3; k++) { if (strlen(f[k]) >= AMS_TXT) { return false; } }
        d = strtod(f[3], &end);
        if (end == f[3] || *end || !(d > 0) || d > 86400) { return false; }
        snprintf(ams.tr[ams.ntr].title, AMS_TXT, "%s", f[0]);
        snprintf(ams.tr[ams.ntr].artist, AMS_TXT, "%s", f[1]);
        snprintf(ams.tr[ams.ntr].album, AMS_TXT, "%s", f[2]);
        ams.tr[ams.ntr].dur_ms = (uint32_t)(d * 1000 + 0.5);
        ams.ntr++;
    }
    return ams.ntr > 0;
}
static bool ams_parse_script(const char *s)
{
    char buf[2048], *save = NULL, *t;
    if (strlen(s) >= sizeof(buf)) { return false; }
    snprintf(buf, sizeof(buf), "%s", s);
    ams.nev = 0;
    for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char *end, *act, *arg; unsigned long ms = strtoul(t, &end, 10); AmsEv *ev;
        static const struct { const char *name; char act; } acts[] = {
            { "play", 'p' }, { "pause", 's' }, { "toggle", 'g' }, { "next", 'n' }, { "prev", 'b' }, { "volup", 'u' }, { "voldown", 'd' },
            { "track", 't' }, { "app", 'a' }, { "title", 'T' }, { "rclist", 'r' }, { "add", '+' }, { "mod", '~' }, { "rem", '-' }, { "ans", 'A' } };
        unsigned i;
        if (end == t || *end != ':' || ams.nev >= AMS_SCRIPT || ms > 100000000ul) { return false; }
        act = end + 1;
        arg = strchr(act, ':');
        if (arg) { *arg++ = 0; }
        for (i = 0; i < G_N_ELEMENTS(acts) && strcmp(acts[i].name, act); i++) { }
        if (i == G_N_ELEMENTS(acts)) { return false; }
        ev = &ams.ev[ams.nev];
        memset(ev, 0, sizeof(*ev));
        ev->t_ns = (int64_t)ms * 1000000; ev->act = acts[i].act;
        if (ams.nev && ev->t_ns < ams.ev[ams.nev - 1].t_ns) { return false; }   /* in time order */
        if (strchr("tTar+~-A", ev->act)) {
            if (!arg || !*arg || strlen(arg) >= AMS_TXT) { return false; }
            snprintf(ev->text, AMS_TXT, "%s", arg);
            if (ev->act == 't') { ev->arg = atoi(arg); if (ev->arg < 0 || (unsigned)ev->arg >= ams.ntr) { return false; } }
            if (strchr("+~-", ev->act)) {
                unsigned long long u = strtoull(arg, &end, 10);
                if (arg[0] < '0' || arg[0] > '9' || *end || u > 0xffffffffull) { return false; }
                ev->arg = (int)(uint32_t)u;
            }
            if (ev->act == 'A') {
                unsigned long w = 0;
                if (!strncmp(arg, "late/", 5)) { w = strtoul(arg + 5, &end, 10); if (arg[5] < '0' || arg[5] > '9' || *end || !w || w > 600000) { return false; } ev->arg = ANS_LATE | (int)(w << 4); }
                else if (!strcmp(arg, "ok")) { ev->arg = ANS_OK; } else if (!strcmp(arg, "never")) { ev->arg = ANS_NEVER; }
                else if (!strcmp(arg, "half")) { ev->arg = ANS_HALF; } else if (!strcmp(arg, "err")) { ev->arg = ANS_ERR; } else { return false; }
            }
            if (ev->act == 'r') { uint8_t l[AMS_RCN]; unsigned ln; if (!ams_parse_list(arg, l, &ln, '/')) { return false; } }
        } else if (arg) { return false; }
        ams.nev++;
    }
    return true;
}
/* Reads every OURS_AIR_AMS_* variable. False (with *bad = the variable's name) on a value the model cannot use. */
static bool ams_init(const char **bad)
{
    const char *v;
    static const char *const def_tracks =
        "Emu Song One|Ours Band|Test Album|215;Second Tune|Ours Band|Test Album|187.5;"
        "Caf\xc3\xa9 Lune|Another Artist|Other Record|242;A Very Long Song Title For Truncation|Ours Band|Long Names Collection|301.25";
    memset(&ams, 0, sizeof(ams));
    ams.inited = true; ams.playing = true; ams.vol16 = 8;
    v = getenv("OURS_AIR_AMS_ANCS");
    ams.with_ancs = !(v && !strcmp(v, "0"));
    if (v && *v && strcmp(v, "0") && strcmp(v, "1")) { *bad = "OURS_AIR_AMS_ANCS"; return false; }
    v = getenv("OURS_AIR_AMS_TRACKS");
    if (!ams_parse_tracks(v && *v ? v : def_tracks)) { *bad = "OURS_AIR_AMS_TRACKS"; return false; }
    v = getenv("OURS_AIR_AMS_APP");
    if (v && strlen(v) >= AMS_TXT) { *bad = "OURS_AIR_AMS_APP"; return false; }
    snprintf(ams.app, AMS_TXT, "%s", v && *v ? v : "EmuPlayer");
    v = getenv("OURS_AIR_AMS_RC_LIST");
    if (!ams_parse_list(v && *v ? v : "0,1,2,3,4", ams.rc_list, &ams.rc_n, ',')) { *bad = "OURS_AIR_AMS_RC_LIST"; return false; }
    v = getenv("OURS_AIR_AMS_RC_ERR");
    if (v && *v) {   /* c:hh pairs */
        char buf[256], *save = NULL, *t;
        if (strlen(v) >= sizeof(buf)) { *bad = "OURS_AIR_AMS_RC_ERR"; return false; }
        snprintf(buf, sizeof(buf), "%s", v);
        for (t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *end; unsigned long c = strtoul(t, &end, 10), code;
            if (end == t || *end != ':' || c > 255) { *bad = "OURS_AIR_AMS_RC_ERR"; return false; }
            code = strtoul(end + 1, &end, 16);
            if (*end || !code || code > 255) { *bad = "OURS_AIR_AMS_RC_ERR"; return false; }
            ams.rc_err[c] = (uint8_t)code;
        }
    }
    v = getenv("OURS_AIR_AMS_SCRIPT");
    if (v && *v && !ams_parse_script(v)) { *bad = "OURS_AIR_AMS_SCRIPT"; return false; }
    ams.t_base_ns = 0; ams.base_ms = 0;
    return true;
}
/* a new link: the subscriptions and registrations are per link (model choice: a reconnect starts with every CCCD off) */
static void ams_link_reset(void)
{
    if (!ams_on() || !ams.inited) { return; }
    ams.cccd_ns = ams.cccd_ds = ams.cccd_rc = ams.cccd_eu = ams.cccd_sc = 0;
    memset(ams.reg, 0, sizeof(ams.reg));
    ams.late_n = 0;
    ams.ea_set = false; ams.sqn = 0; ams.pwn = 0; ams.pwh = 0; ams.pw_err = 0;
}
static void ams_script_apply(const AmsEv *ev)
{
    unsigned d = 0;
    if (strchr("+~-A", ev->act)) {   /* the notifications: nothing of the player changes */
        ams_log("C> script t=%" PRId64 " ms: %s %s (the phone side)", ev->t_ns / 1000000, ev->act == '+' ? "add" : ev->act == '~' ? "mod" : ev->act == '-' ? "rem" : "ans", ev->text);
        if (ev->act == 'A') { ams.ans_mode = (unsigned)ev->arg & 15u; ams.ans_ms = (uint32_t)ev->arg >> 4; } else { ant_script(ev->act, (uint32_t)ev->arg); }
        return;
    }
    switch (ev->act) {
    case 'p': d = ams_command(0); break;
    case 's': d = ams_command(1); break;
    case 'g': d = ams_command(2); break;
    case 'n': d = ams_command(3); break;
    case 'b': d = ams_command(4); break;
    case 'u': d = ams_command(5); break;
    case 'd': d = ams_command(6); break;
    case 't': ams.cur = (unsigned)ev->arg < ams.ntr ? (unsigned)ev->arg : 0; ams_set_elapsed(0); d = D_TRACK | D_PINFO | D_QIDX; break;
    case 'a': snprintf(ams.app, AMS_TXT, "%s", ev->text); d = D_PNAME | D_PINFO | D_RCLIST; break;   /* an app change re-sends the list (model choice) */
    case 'T': if (ams.ntr) { snprintf(ams.tr[ams.cur].title, AMS_TXT, "%s", ev->text); } d = D_TRACK & (1u << (8 + 2)); break;
    case 'r': (void)ams_parse_list(ev->text, ams.rc_list, &ams.rc_n, '/'); d = D_RCLIST; break;
    default: break;
    }
    ams_log("C> script t=%" PRId64 " ms: %s%s%s (the phone side)", ev->t_ns / 1000000,
            ev->act == 'p' ? "play" : ev->act == 's' ? "pause" : ev->act == 'g' ? "toggle" : ev->act == 'n' ? "next" : ev->act == 'b' ? "prev" :
            ev->act == 'u' ? "volup" : ev->act == 'd' ? "voldown" : ev->act == 't' ? "track" : ev->act == 'a' ? "app" : ev->act == 'T' ? "title" : "rclist",
            ev->text[0] ? " " : "", ev->text);
    ams_state_log("script");
    ams_changed(d);
}
/* once per connection event, after the central's own clients: due script events, then the waiting server PDUs */
static void ams_tick(int64_t now_ns)
{
    if (!ams_on() || !ams.inited) { return; }
    if (!ams.announced) {
        ams.announced = true;
        ams_log("server on (HARNESS ASSUMPTION H109): GATT 0x0001-0x0004 (Service Changed 0x0003); %sAMS 0x002f-0x0037 (Remote Command 0x0031, Entity Update 0x0034, Entity Attribute 0x0037); "
                "%u tracks, %u supported commands, %u script events", ams.with_ancs ? "ANCS 0x0020-0x0028 (NS 0x0022, CP 0x0025, DS 0x0027); " : "ANCS left out; ",
                ams.ntr, ams.rc_n, ams.nev);
        ams_state_log("start");
    }
    while (ams.next_ev < ams.nev && ams.ev[ams.next_ev].t_ns <= now_ns) { ams_script_apply(&ams.ev[ams.next_ev++]); }
    if (ams.late_n && now_ns >= ams.late_ns) { unsigned n = ams.late_n; ams.late_n = 0; ams_log("C> the late answer goes out"); ant_ds(ams.late, n <= ANT_DS ? n : ANT_DS); }
    ams_drain();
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
    uint8_t pdu[3 + 255 + 4];  /* the longest PDU (251 payload, 255 with MIC) plus slack */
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
        if (len <= 255 && (uint64_t)pp + len <= sz) {
            memcpy(pdu, em + pp, len);
            if (enc.keys_ok && (rd16(em, cs + 2) & 4) && llid != 1 && len >= 5) {
                /* the firmware's TX encrypt flag (CS+0x02 bit 2) is on: its header length includes the 4 MIC bytes and the buffer
                 * holds the plaintext; the real hardware would encrypt it. HARNESS ASSUMPTION model of that hardware: our CCM
                 * encrypts (peripheral->central, counter p2c), then our central decrypts it and checks the MIC. */
                uint8_t ct[260], back[260];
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
            } else if (llid == 2 && len >= 2 && (unsigned)(pdu[0] | (pdu[1] << 8)) + 4 > len &&
                       (unsigned)(pdu[0] | (pdu[1] << 8)) + 4 <= sizeof(cn.l2)) {
                memcpy(cn.l2, pdu, len); cn.l2n = len;   /* start fragment of a longer L2CAP PDU: wait for continuations */
            } else if (llid == 2) {
                cn.l2n = 0;
                central_att(pdu, len);
            } else if (llid == 1 && len && cn.l2n) {
                unsigned want = (unsigned)(cn.l2[0] | (cn.l2[1] << 8)) + 4;
                if (cn.l2n + len > want) {
                    if (air_log) { fprintf(air_log, "# P> L2CAP continuation overruns the announced length (%u + %u > %u): dropped\n", cn.l2n, len, want); }
                    cn.l2n = 0;
                } else {
                    memcpy(cn.l2 + cn.l2n, pdu, len); cn.l2n += len;
                    if (cn.l2n == want) { cn.l2n = 0; central_att(cn.l2, want); }
                }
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
    ams_tick(now_ns);
    /* 2) the central's PDU for this event: queued answer or an empty PDU (first one carries the sync time) */
    {
        unsigned cllid = 1, clen = 0, hw, qi = 0;
        bool from_q = false, c2p_used = false;
        if (enc.data_paused) {   /* encryption start in progress: the first queued PDU the procedure allows (see data_paused); the rest wait in order */
            while (qi < cn.qn && !enc_pause_allows(&cn.q[qi])) { qi++; }
        }
        if (qi < cn.qn) {   /* the PDU leaves the queue only once the ring took it (a full ring slot no longer loses it) */
            cllid = cn.q[qi].llid; clen = cn.q[qi].len;
            memcpy(pdu, cn.q[qi].data, clen);
            from_q = true;
        } else if (cn.qn && air_log) {
            fprintf(air_log, "# C> ENC %u queued data PDU(s) held until the encryption start is over (empty PDU sent)\n", cn.qn);   /* the text is kept as it was; the held PDUs may include LL control PDUs */
        }
        if (enc.keys_ok && cllid != 1 && clen > 0) {
            uint8_t ct[260];
            bool rxon = (rd16(em, cs + 2) & 2) != 0;
            if (air_log) { fprintf(air_log, "# C> ENC HW-CCM rx counter %" PRIu64 " llid %u plain_len %u firmware RX-decrypt flag (CS+0x02 bit1) %s\n", enc.c2p_ctr, cllid, clen, rxon ? "ON" : "off"); }
            if (rxon) {
                /* the firmware expects an encrypted packet: header length = payload + 4 (MIC), the buffer holds the decrypted
                 * payload. HARNESS ASSUMPTION model of the receiving hardware: encrypt with our CCM (central->peripheral,
                 * counter c2p) as on air, then hand over the decrypted payload plus the MIC. */
                ours_le_ccm_encrypt(enc.sk, enc.iv, enc.c2p_ctr, 1, (uint8_t)cllid, pdu, clen, ct);
                memcpy(pdu + clen, ct + clen, 4);
                clen += 4;
                c2p_used = true;   /* the counter advances only once the ring took the PDU (below): a PDU that waits for a full ring
                                    * slot is sent again with the same counter, so the same ciphertext and MIC, as a link layer
                                    * retransmission would be (H116) */
            }
        }
        hw = cllid | (cn.c_nesn << 2) | (cn.c_sn << 3);
        if (ring_put(em, sz, ridx, hw | (clen << 8), pdu, clen, ch << 8, slot, fine)) {
            if (from_q) {
                memmove(&cn.q[qi], &cn.q[qi + 1], (cn.qn - 1 - qi) * sizeof(cn.q[0]));
                cn.qn--;
            }
            if (c2p_used) {
                enc.c2p_ctr++;
            }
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
    if (cn.l2n > sizeof(cn.l2)) { cn.l2n = 0; }
    if (cn.att_mtu > 517) { cn.att_mtu = 23; }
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
    if (ams_on()) {   /* the AMS peer's indices, flags and texts (saved only with OURS_AIR_AMS on) */
        bool *flags[] = { &ams.inited, &ams.with_ancs, &ams.playing, &ams.announced, &ams.ea_set };
        for (unsigned i = 0; i < G_N_ELEMENTS(flags); i++) { uint8_t b; memcpy(&b, flags[i], 1); b = b != 0; memcpy(flags[i], &b, 1); }
        if (ams.sqn > AMS_SQ) { ams.sqn = AMS_SQ; }
        for (unsigned i = 0; i < AMS_SQ; i++) { if (ams.sq[i].len > sizeof(ams.sq[i].data)) { ams.sq[i].len = sizeof(ams.sq[i].data); } }
        if (ams.ntr < 1 || ams.ntr > AMS_TRACKS) { ams.ntr = 1; }
        if (ams.cur >= ams.ntr) { ams.cur = 0; }
        for (unsigned i = 0; i < AMS_TRACKS; i++) { ams.tr[i].title[AMS_TXT - 1] = ams.tr[i].artist[AMS_TXT - 1] = ams.tr[i].album[AMS_TXT - 1] = 0; }
        ams.app[AMS_TXT - 1] = 0;
        if (ams.nev > AMS_SCRIPT) { ams.nev = AMS_SCRIPT; }
        if (ams.next_ev > ams.nev) { ams.next_ev = ams.nev; }
        for (unsigned i = 0; i < AMS_SCRIPT; i++) { ams.ev[i].text[AMS_TXT - 1] = 0; }
        if (ams.rc_n > AMS_RCN) { ams.rc_n = AMS_RCN; }
        if (ams.vol16 > 16) { ams.vol16 = 16; }
        ams.shuffle %= 3; ams.repeat %= 3;
        if (ams.ea_ent > 2 || ams.ea_attr >= ams_attr_count[ams.ea_ent]) { ams.ea_set = false; ams.ea_ent = ams.ea_attr = 0; }
        if (ams.pwn > sizeof(ams.pw)) { ams.pwn = 0; }
        if (ams.nt_n > ANT_N) { ams.nt_n = ANT_N; }
        if (ams.late_n > ANT_DS) { ams.late_n = 0; }
    }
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
    if (ams_on()) {   /* only with the switch on, so a snapshot of a run without it keeps its old layout */
        s4_xfer(io, &ams, sizeof(ams));
    }
    air_clamp_loaded_state();
}

void ours_air_check_env(void)
{
    const char *bad = "";

    ota_air_init();   /* OURS_AIR_OTA (H111): checked here, before the machine runs */

    if (ams_on()) {   /* OURS_AIR_AMS: the AMS peer reads and checks its variables once, here, before the machine runs */
        if (!ams_init(&bad)) {
            fprintf(stderr, "ours-air: %s has a value the AMS peer cannot use (see the AMS peer comment in ours_btc_air.c)\n", bad);
            exit(1);
        }
        fprintf(stderr, "ours-air: AMS peer on (HARNESS ASSUMPTION H109): %s%u tracks, %u supported commands, %u script events\n",
                ams.with_ancs ? "ANCS + AMS, " : "AMS only (no ANCS), ", ams.ntr, ams.rc_n, ams.nev);
    }
}

void ours_air_s4_register(void)
{
    s4_register("ours-air", ours_air_s4_xfer, NULL);
}
