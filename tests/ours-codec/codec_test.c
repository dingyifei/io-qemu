/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of the microphone (hw/arm/ours_codec_mic.h) together with the DMA model that takes its samples (hw/arm/best1700_dma.c);
 * both real files. It plays a guest's sequence: the Bluetooth core links a ring of three blocks and starts its DMA, the AP sets the
 * chip up and switches the microphone on. usage: codec_test <directory for a sample file>   exit 0 = pass */
#include "dma_under_test.c"
#include "qemu/host-utils.h"
#include "codec_under_test.h"

int64_t shim_clock_ns; QEMUTimer shim_timers[8]; unsigned shim_timer_n, shim_bad; int qemu_loglevel;
#define RAM 0x20000000u
#define RING (RAM + 0x1000)
#define BLOCKS 3
static uint8_t ram[0x10000];
static Best1700Dma dma;
static AddressSpace as;
static int line, fails;
static unsigned dma_errors;

bool ours_lenient_on(const char *d) { (void)d; return false; }
MemTxResult ours_lenient_access(const char *d, hwaddr o, bool w, uint64_t v) { (void)d; (void)o; (void)w; (void)v; return MEMTX_ERROR; }
MemTxResult ours_lenient_rd_site(const char *d, hwaddr o, uint64_t *v, MemTxResult r) { (void)d; (void)o; (void)v; return r; }

#define CHECK(c, ...) do { if (!(c)) { fails++; if (fails < 30) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)
#define MS 1000000LL

/* the bus: RAM, and the chip under the rules of its own region ops */
MemTxResult shim_bus(hwaddr a, uint8_t *p, unsigned n, bool write)
{
    if (a >= RAM && a + n <= RAM + sizeof(ram)) {
        memcpy(write ? ram + (a - RAM) : p, write ? p : ram + (a - RAM), n);
        return MEMTX_OK;
    }
    if (a >= OURS_CODEC_BASE && a + n <= OURS_CODEC_BASE + OURS_CODEC_SIZE && !(a & (n - 1)) &&
        n >= ours_codec_ops.valid.min_access_size && n <= ours_codec_ops.valid.max_access_size) {
        uint64_t v = 0;
        if (write) { memcpy(&v, p, n); ours_codec_ops.write(NULL, a - OURS_CODEC_BASE, v, n); }
        else { v = ours_codec_ops.read(NULL, a - OURS_CODEC_BASE, n); memcpy(p, &v, n); }
        return MEMTX_OK;
    }
    return MEMTX_ERROR;
}
static bool put(uint32_t off, uint32_t v, unsigned n) { return shim_bus(OURS_CODEC_BASE + off, (uint8_t *)&v, n, true) == MEMTX_OK; }
static uint32_t get(uint32_t off, unsigned n) { uint32_t v = 0; CHECK(shim_bus(OURS_CODEC_BASE + off, (uint8_t *)&v, n, false) == MEMTX_OK, "read +%x", off); return v; }
static void rmw(uint32_t off, uint32_t clear, uint32_t set) { CHECK(put(off, (get(off, 4) & ~clear) | set, 4), "write +%x", off); }

static bool ready(void *o, uint32_t source, unsigned beats) { (void)o; return source == OURS_CODEC_BASE + OURS_CODEC_PORT2 && ours_codec_ready(beats); }

static void run_to(int64_t t)
{
    for (;;) {
        QEMUTimer *n = NULL;
        for (unsigned i = 0; i < shim_timer_n; i++) {
            if (shim_timers[i].on && shim_timers[i].at <= t && (!n || shim_timers[i].at < n->at)) { n = &shim_timers[i]; }
        }
        if (!n) { break; }
        shim_clock_ns = MAX(shim_clock_ns, n->at); n->on = false; n->cb(n->opaque);
    }
    shim_clock_ns = t;
}
static bool idle(void) { for (unsigned i = 0; i < shim_timer_n; i++) { if (shim_timers[i].on) { return false; } } return true; }

static void dw(uint32_t o, uint32_t v) { MemTxAttrs a = { 0 }; CHECK(best1700_dma_write(&dma, o, v, 4, a) == MEMTX_OK, "dma +%x = %x", o, v); }
static uint32_t dr(uint32_t o) { MemTxAttrs a = { 0 }; uint64_t v; CHECK(best1700_dma_read(&dma, o, &v, 4, a) == MEMTX_OK, "dma read +%x", o); return v; }

static unsigned ch;
static uint32_t block_bytes;
/* the Bluetooth core: ring of three linked blocks, 16 bit on both sides, an end interrupt on each */
static void dma_start(unsigned channel, uint32_t bytes)
{
    uint32_t d[4], control = (bytes / 2) | (1u << 18) | (1u << 21) | DMA_DST_INC | DMA_TC_REQUEST;

    ch = channel; block_bytes = bytes;
    memset(ram, 0xaa, sizeof(ram));
    for (unsigned i = 0; i < BLOCKS; i++) {
        d[0] = OURS_CODEC_BASE + OURS_CODEC_PORT2; d[1] = RING + i * bytes; d[2] = RAM + 16 * ((i + 1) % BLOCKS); d[3] = control;
        for (unsigned k = 0; k < 4; k++) { stl_le_p(ram + 16 * i + 4 * k, d[k]); }
    }
    dw(0x30, 1);
    for (unsigned k = 0; k < 4; k++) { dw(0x100 + 0x20 * ch + 4 * k, ldl_le_p(ram + 4 * k)); }
    dw(0x110 + 0x20 * ch, (6 << 1) | (2 << 11) | DMA_ERROR_MASK | DMA_TC_MASK);
    dw(0x110 + 0x20 * ch, dr(0x110 + 0x20 * ch) | 1);
}
static void dma_stop(void)
{
    dw(0x110 + 0x20 * ch, dr(0x110 + 0x20 * ch) | DMA_HALT);
    CHECK(!(dr(0x110 + 0x20 * ch) & DMA_ACTIVE), "the channel stays active after the halt");
    dw(0x110 + 0x20 * ch, dr(0x110 + 0x20 * ch) & ~1u);
    dw(0x08, 1u << ch); dw(0x10, 1u << ch);
}
static uint32_t at(void) { return dr(0x104 + 0x20 * ch) - RING; }

/* the AP: the registers of a capture at `div` code and quantity q, n channels; then the microphone */
static void ap_setup(unsigned code, double q, unsigned n)
{
    rmw(0x744, 7, 1);
    rmw(0x7c0, 1u << 20, 0); put(0x7d0, (uint32_t)(24000000.0 / q * (1u << 30)), 4); rmw(0x7c0, 0xe0000, (1u << 20) | ((n - 1) << 17));
    rmw(0x7b0, 7u << 25, code << 25);
}
static void mic_on(unsigned n)
{
    for (unsigned i = 0; i < n; i++) { rmw(0x700, 0, 2u << i); }
    rmw(0x704, 0, 0xff); rmw(0x704, 0xff, 0);
    rmw(0x708, 0xf, 4); rmw(0x700, 0, 1u << 20); rmw(0x700, 0, 1);
}
static void mic_off(void) { rmw(0x700, 0x1ff, 0); rmw(0x700, 1u << 20, 0); rmw(0x704, 0, 0xff); rmw(0x704, 0xff, 0); }
static bool all(const uint8_t *p, uint8_t v, size_t n) { while (n--) { if (*p++ != v) { return false; } } return true; }
/* interrupt handler: counts and clears. Runs to time t in steps of 1 ms, checks that every block comes within `slack` ns of its due time */
static unsigned blocks_until(int64_t t, int64_t t0, double per_block_ns, int64_t slack)
{
    unsigned n = 0;
    while (shim_clock_ns < t) {
        int64_t next = t;
        for (unsigned i = 0; i < shim_timer_n; i++) { if (shim_timers[i].on) { next = MIN(next, shim_timers[i].at); } }
        run_to(MAX(next, shim_clock_ns));
        if (line) {
            int64_t due = t0 + (int64_t)((n + 1) * per_block_ns);
            n++;
            CHECK(shim_clock_ns - due >= -slack && shim_clock_ns - due <= slack, "block %u at %" PRId64 " ns, due %" PRId64, n, shim_clock_ns, due);
            CHECK(dr(0x04) == 1u << ch && dr(0x0c) == 0, "interrupt status %x error %x", dr(0x04), dr(0x0c));
            dw(0x08, 1u << ch);
            CHECK(!line, "the interrupt line stays up after the clear");
        } else if (next == t) { break; }
    }
    dma_errors += dr(0x18);
    return n;
}

static void test_registers(void)
{
    CHECK(!ours_codec_in_use() && idle(), "something runs before the first access");
    CHECK(get(0x7f0, 4) == 0, "+7f0 after a reset");
    CHECK(ours_codec_in_use(), "the first access is not noted");
    static const uint16_t back[] = { 0x00, 0x60, 0x84, 0x98, 0xc4, 0xc8, 0xe4, 0x7b0, 0x7c0, 0x7c4, 0x7f0, 0x7f8, 0x4400, 0x47e8, 0x5400, 0x57e8 };
    for (unsigned i = 0; i < G_N_ELEMENTS(back); i++) {
        uint32_t v = (0x5a000000u + i * 0x10101u) & ~0xfffu;
        CHECK(put(back[i], v, 4) && get(back[i], 4) == v, "+%x does not read back", back[i]);
        put(back[i], 0, 4);
    }
    put(0x84, 0x66223344, 4); put(0x86, 0xaabb, 2); put(0x84, 0xcc, 1);
    CHECK(get(0x84, 4) == 0xaabb33cc && get(0x86, 2) == 0xaabb && get(0x85, 1) == 0x33, "narrow accesses: %x", get(0x84, 4));
    put(0x84, 0, 4);
    CHECK(idle(), "registers alone start a timer");
}

static void test_open_close(unsigned channel)
{
    const uint32_t bytes = 7680;   /* 3 channels at 16000, 80 ms */
    int64_t t0;

    ap_setup(3, 24576000, 3);
    dma_start(channel, bytes);
    run_to(shim_clock_ns + 500 * MS);
    CHECK(idle() && at() == 0 && !line, "the DMA runs although the microphone is off");
    mic_on(3); t0 = shim_clock_ns;
    CHECK(ours_codec.rate == 16000 && ours_codec.channels == 3 && ours_codec.bits == 16, "format %u x %u, %u bit", ours_codec.rate, ours_codec.channels, ours_codec.bits);
    run_to(t0 + 80 * MS - 1);
    CHECK(!line && at() == 0 && all(ram + 0x1000, 0xaa, bytes), "a block before its time");
    run_to(t0 + 80 * MS + 2000);
    CHECK(line == 1 && dr(0x14) == 1u << ch, "no end interrupt after 80 ms");
    CHECK(at() == bytes && all(ram + 0x1000, 0, bytes) && all(ram + 0x1000 + bytes, 0xaa, 2 * bytes), "block 1 is not silence or not alone, DMA at %u", at());
    dw(0x08, 1u << ch);
    CHECK(!line, "line");
    run_to(t0 + 240 * MS + 2000);
    CHECK(at() == 0 && all(ram + 0x1000, 0, 3 * bytes), "the ring is not round after three blocks: %u", at());
    dw(0x08, 1u << ch);
    /* close in this order: first the DMA, then the AP */
    run_to(t0 + 300 * MS);
    dma_stop(); memset(ram + 0x1000, 0xaa, 3 * bytes);
    run_to(t0 + 310 * MS); mic_off();
    CHECK(!ours_codec.on && idle(), "still running after the close");
    run_to(t0 + 3000 * MS);
    CHECK(!line && all(ram + 0x1000, 0xaa, 3 * bytes), "samples after the close");
    /* open again: the count starts anew, whatever the phase of the first time was */
    dma_start(channel, bytes); run_to(shim_clock_ns + 7 * MS); mic_on(3); t0 = shim_clock_ns;
    CHECK(blocks_until(t0 + 1000 * MS + 2000, t0, 80e6, 2000) == 12, "second open: not 12 blocks in 1 s");
    /* the AP alone switches off: the DMA waits, nothing comes; on again: it goes on */
    mic_off(); CHECK(idle(), "a timer after the AP's switch-off"); run_to(shim_clock_ns + 1000 * MS); CHECK(!line, "a block without a microphone");
    mic_on(3); t0 = shim_clock_ns;
    CHECK(blocks_until(t0 + 400 * MS + 2000, t0, 80e6, 2000) == 5, "third open");
    dma_stop(); mic_off();
}

static void test_pace(void)
{
    int64_t t0;
    unsigned n;

    /* 2 channels, 5120 bytes = 80 ms; ten minutes */
    ap_setup(3, 24576000, 2); dma_start(1, 5120); mic_on(2); t0 = shim_clock_ns;
    n = blocks_until(t0 + 600000 * MS + 2000, t0, 80e6, 2000);
    CHECK(n == 7500, "2 channels: %u blocks in 600 s", n);
    CHECK(ours_codec.taken == 600ull * 32000 && !ours_codec.lost, "samples %" PRIu64 " lost %" PRIu64, ours_codec.taken, ours_codec.lost);
    dma_stop(); mic_off();
    /* a rate whose block is no whole number of ns: the rounding must not add up */
    ap_setup(0, 22579200, 1); dma_start(1, 2000); mic_on(1); t0 = shim_clock_ns;
    CHECK(ours_codec.rate == 44100, "rate %u", ours_codec.rate);
    n = blocks_until(t0 + 300000 * MS + 2000, t0, 1e12 / 44100, 2000);
    CHECK(n == 13230, "44100: %u blocks in 300 s", n);
    dma_stop(); mic_off();
}

static void test_late_and_lost(void)
{
    int64_t t0;

    /* the microphone first, the DMA 50 ms later: what nobody took is lost but for the FIFO (64 samples) */
    ap_setup(3, 24576000, 3); mic_on(3); run_to(shim_clock_ns + 50 * MS); t0 = shim_clock_ns;
    CHECK(idle(), "a timer although nobody takes samples");
    dma_start(0, 7680);
    CHECK(blocks_until(t0 + 800 * MS, t0 - 64 * 1000000000LL / 48000, 80e6, 25000) == 10, "late DMA");
    CHECK(ours_codec.lost == 50 * 48 - 64, "lost %" PRIu64, ours_codec.lost);
    /* halted for a second, then on: no burst of old blocks */
    dw(0x110, dr(0x110) | DMA_HALT); run_to(shim_clock_ns + 1000 * MS); CHECK(!line, "a block while halted");
    dw(0x110, dr(0x110) & ~DMA_HALT); t0 = shim_clock_ns;
    CHECK(blocks_until(t0 + 400 * MS, t0 - 64 * 1000000000LL / 48000, 80e6, 25000) == 5, "after the halt");
    CHECK(ours_codec.lost > 40000, "lost %" PRIu64, ours_codec.lost);
    dma_stop(); mic_off();
}

static void test_small_wait(void)
{
    uint64_t lost0, gone0;

    /* a wait for a block of 16 samples that nobody came back to, found with about 40 samples made: more than 2 x 16 but
     * less than the FIFO (64), so nothing is lost and nothing is handed out twice */
    ap_setup(3, 24576000, 3); mic_on(3);
    CHECK(!ours_codec_ready(16), "16 samples ready at once");
    lost0 = ours_codec.lost; gone0 = ours_codec.gone;
    shim_clock_ns += 40 * 1000000000LL / 48000;
    CHECK(ours_codec_ready(16), "16 samples not ready after 40 were made");
    CHECK(ours_codec.lost == lost0 && ours_codec.gone == gone0, "small wait: lost %" PRIu64 " (was %" PRIu64 "), gone %" PRIu64
          " (was %" PRIu64 ")", ours_codec.lost, lost0, ours_codec.gone, gone0);
    mic_off();
}

static void test_reset(void)
{
    int64_t t0;

    ap_setup(3, 24576000, 3); dma_start(2, 7680); mic_on(3); t0 = shim_clock_ns;
    CHECK(blocks_until(t0 + 200 * MS, t0, 80e6, 2000) == 2, "before the reset");
    best1700_dma_reset(&dma); ours_codec_reset();   /* the order of best1700_reset */
    CHECK(!ours_codec.on && idle() && !line, "running after the reset");
    for (unsigned o = 0; o < OURS_CODEC_SIZE; o += 4) { if (o != 0x71c) { CHECK(get(o, 4) == 0, "+%x after the reset", o); } }
    memset(ram, 0xaa, sizeof(ram)); run_to(shim_clock_ns + 2000 * MS);
    CHECK(!line && all(ram, 0xaa, sizeof(ram)) && idle(), "samples after the reset");
    ap_setup(3, 24576000, 3); dma_start(2, 7680); mic_on(3); t0 = shim_clock_ns;
    CHECK(blocks_until(t0 + 800 * MS + 2000, t0, 80e6, 2000) == 10, "open after the reset");
    dma_stop(); mic_off();
}

static void test_rates(void)
{
    static const struct { unsigned code; double q; unsigned rate; } r[] = {
        { 3, 24576000, 16000 }, { 2, 24576000, 24000 }, { 1, 24576000, 32000 }, { 0, 24576000, 48000 }, { 7, 24576000, 96000 }, { 0, 22579200, 44100 } };
    unsigned rate;

    for (unsigned i = 0; i < G_N_ELEMENTS(r); i++) {
        ap_setup(r[i].code, r[i].q, 1);
        CHECK(ours_codec_rate(&rate) && rate == r[i].rate, "rate %u, expected %u", rate, r[i].rate);
    }
    ap_setup(5, 24576000, 1); CHECK(!ours_codec_rate(&rate) && rate == 16000, "a code with no divider gave %u", rate);
    /* the main codec's microphone: registers only */
    rmw(0x00, 0, 1u << 11); rmw(0x00, 0, 1u << 1); CHECK(idle() && ours_codec.main_on, "main codec"); rmw(0x00, 2, 0); CHECK(!ours_codec.main_on, "main codec off");
}

static void test_file(const char *dir)
{
    char name[1024];
    FILE *f;
    int64_t t0;

    snprintf(name, sizeof(name), "%s/mic.raw", dir); f = fopen(name, "wb"); CHECK(f, "cannot write %s", name); if (!f) { return; }
    for (int i = 0; i < 2000; i++) { int v = i * 13 - 9000; fputc(v & 0xff, f); fputc((v >> 8) & 0xff, f); }
    fclose(f);
    ours_codec_load_file(name);
    for (int k = 0; k < 2; k++) {   /* each time the microphone goes on, the file starts anew */
        ap_setup(3, 24576000, 3); dma_start(0, 7680); mic_on(3); t0 = shim_clock_ns;
        run_to(t0 + 160 * MS + 2000);
        for (int i = 0; i < 2 * 1280 * 3; i++) {
            int16_t v = (int16_t)lduw_le_p(ram + 0x1000 + 2 * i), w = i / 3 < 2000 ? i / 3 * 13 - 9000 : 0;
            if (v != w) { CHECK(false, "file sample %d is %d, not %d", i, v, w); break; }
        }
        dma_stop(); mic_off();
    }
}

int main(int argc, char **argv)
{
    best1700_dma_init(&dma, NULL, "gpdma", 6, &as);
    best1700_dma_set_irq(&dma, &line);
    best1700_dma_connect_periph_ready(&dma, NULL, ready);
    ours_codec_create(NULL, &dma);
    run_to(1000 * MS);
    test_registers();
    test_open_close(0);
    test_open_close(5);
    test_pace();
    test_late_and_lost();
    test_small_wait();
    test_reset();
    test_rates();
    test_file(argc > 1 ? argv[1] : ".");
    CHECK(!shim_bad && !dma_errors, "%u unsupported accesses, DMA errors %x", shim_bad, dma_errors);
    printf("codec microphone: %d failed\n", fails);
    return fails != 0;
}
