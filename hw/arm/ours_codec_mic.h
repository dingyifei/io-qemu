/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours (HARNESS): the glasses' audio chip ("codec") as far as the microphone needs it. Included once, by best1700.c, and by
 * the host test tests/ours-codec/codec_test.c. State is file-scope: nothing is added to the machine's pinned structs.
 *
 * What it does: the chip's registers keep what is written; while the AP has switched the microphone of capture block 2 ("codec2" here)
 * on, samples appear at the chip's data port at the rate and channel count the AP set up, paced by the virtual clock; the Bluetooth
 * core's DMA takes them in its own block size and raises its own end interrupt. The samples are silence, or a file's.
 * What it does not do: sound output, the microphones of the main block and of block 3 (registers only), filters, gain, the chip's
 * clocks, pins and power, any interrupt of the chip itself, anything the sound processor would compute.
 *
 * The register layout below is the model's reading of the chip; what is not known is an assumption with a number:
 * H100 registers: every register is 0 after a reset and reads back what was written; no bit is set or cleared by the chip itself.
 *      One chip, seen by all three cores. Its size, 0x8000, is assumed: it covers the registers up to +0x7f8 and the filter tables
 *      at +0x4400 and +0x5400.
 * H101 pace: sample n is ready n/(rate x channels) seconds after the microphone went on. The DMA model moves a block in one piece, so a
 *      block is handed over at the moment its last sample is ready; on the glasses the DMA address moves on sample by sample. What nobody
 *      takes is lost, except the newest OURS_CODEC_FIFO samples (size assumed). Writing the FIFO-reset bits starts the count again.
 * H102 format: channels = number of bits set in +0x700 bits 1..8 (one per used input). Rate = base / divider: the divider's code is
 *      in +0x7b0 bits 25..27, the resampler's ratio 24000000/q is a 2.30 number in +0x7d0, on with +0x7c0 bit 20.
 *      Assumed: base = q/256, which gives the usual audio rates (16000 to 96000, and 44100); resampler off: base 96000. A code with
 *      no divider: 16000, and the log says so.
 * H103 samples: silence is the value 0 on every channel. A file's samples go to all channels alike, because the order of the channels is
 *      not known; file time runs from the moment the microphone goes on; after its end comes silence.
 * H104 (best1700.c) the Bluetooth core's second DMA has six channels (the model had four); the two new ones have no time-stamp capture.
 *
 * OURS_MIC_FILE=<file>: raw 16-bit little-endian samples, one channel, at the rate of the capture (the "microphone on" log line
 * prints it). Without it: silence. Until a core touches the chip nothing is scheduled and nothing is logged. */
#ifndef OURS_CODEC_MIC_H
#define OURS_CODEC_MIC_H

#define OURS_CODEC_BASE 0x50300000u
#define OURS_CODEC_SIZE 0x8000u
#define OURS_CODEC_MAIN 0x000u      /* bit 1 main codec capture, bit 11 its DMA */
#define OURS_CODEC_CTL2 0x700u      /* bit 0 codec2 capture, bits 1..8 its channels, bit 20 its DMA */
#define OURS_CODEC_FIFO2 0x704u     /* bits 0..7 FIFO reset of codec2 */
#define OURS_CODEC_PORT2 0x71cu     /* codec2 data port */
#define OURS_CODEC_WIDTH 0x744u     /* bits 0..2: 1 = 16 bit, 2 = 24, 4 = 32 */
#define OURS_CODEC_DIV2 0x7b0u
#define OURS_CODEC_RSMP 0x7c0u
#define OURS_CODEC_RATIO2 0x7d0u
#define OURS_CODEC_FIFO 64u         /* H101 */
#define OURS_CODEC_FILE_MAX (256u << 20)

static struct {
    uint32_t reg[OURS_CODEC_SIZE / 4];
    MemoryRegion io, view[3];
    QEMUTimer *timer;
    Best1700Dma *dma;               /* the DMA that takes codec2's samples */
    const int16_t *file;
    size_t file_n;
    bool touched, main_on, on, waiting;
    unsigned strange;               /* accesses outside the known registers, logged up to 8 */
    unsigned opens, rate, channels, bits, want;
    uint32_t per_s;                 /* samples per second, all channels together */
    int64_t t0;                     /* sample count 0 */
    uint64_t gone;                  /* samples taken or lost since t0 */
    uint64_t lost, blocks, taken;
} ours_codec;

static int64_t ours_codec_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint64_t ours_codec_produced(int64_t now)
{
    return muldiv64(now - ours_codec.t0, ours_codec.per_s, NANOSECONDS_PER_SECOND);
}

/* H102. Returns false when the registers hold no known rate. */
static bool ours_codec_rate(unsigned *rate)
{
    static const uint8_t divider[8] = { 2, 3, 4, 6, 8, 0, 0, 1 };
    unsigned div = divider[(ours_codec.reg[OURS_CODEC_DIV2 / 4] >> 25) & 7];
    uint32_t ratio = ours_codec.reg[OURS_CODEC_RATIO2 / 4];
    double base = 96000;

    if ((ours_codec.reg[OURS_CODEC_RSMP / 4] & (1u << 20)) && ratio) {
        base = 24000000.0 * (1u << 30) / ratio / 256;
    }
    *rate = div ? (unsigned)(base / div + 0.5) : 0;
    if (*rate < 7000 || *rate > 400000) {
        *rate = 16000;
        return false;
    }
    return true;
}

static void ours_codec_start(const char *why)
{
    bool known = ours_codec_rate(&ours_codec.rate);
    unsigned w = ours_codec.reg[OURS_CODEC_WIDTH / 4] & 7;

    ours_codec.channels = ctpop32(ours_codec.reg[OURS_CODEC_CTL2 / 4] & 0x1fe);
    ours_codec.bits = w == 1 ? 16 : w == 2 ? 24 : w == 4 ? 32 : 0;
    ours_codec.per_s = ours_codec.rate * ours_codec.channels;
    ours_codec.t0 = ours_codec_now();
    ours_codec.gone = ours_codec.lost = ours_codec.blocks = ours_codec.taken = 0;
    ours_codec.on = true;
    ours_codec.waiting = false;
    ours_codec.opens++;
    fprintf(stderr, "ours-codec: microphone on n=%u t=%" PRId64 " ms rate=%u%s channels=%u bits=%u source=%s%s\n",
            ours_codec.opens, ours_codec.t0 / 1000000, ours_codec.rate, known ? "" : " (ASSUMED, the registers hold no known rate)",
            ours_codec.channels, ours_codec.bits, ours_codec.file ? "file" : "silence", why);
    best1700_dma_kick(ours_codec.dma);
}

static void ours_codec_stop(const char *why)
{
    ours_codec.on = false;
    ours_codec.waiting = false;
    timer_del(ours_codec.timer);
    fprintf(stderr, "ours-codec: microphone off n=%u t=%" PRId64 " ms after %" PRId64 " ms: blocks=%" PRIu64 " samples=%" PRIu64
            " lost=%" PRIu64 "%s\n", ours_codec.opens, ours_codec_now() / 1000000, (ours_codec_now() - ours_codec.t0) / 1000000,
            ours_codec.blocks, ours_codec.taken, ours_codec.lost, why);
}

/* The DMA asks: can the port hand over `beats` samples now? If not, the timer is set to the moment it can. */
static bool ours_codec_ready(unsigned beats)
{
    int64_t now = ours_codec_now(), due;
    uint64_t made, have;

    if (!ours_codec.on || !ours_codec.per_s || !beats) {
        return false;
    }
    made = ours_codec_produced(now);
    have = made - ours_codec.gone;
    /* a new wait finds only the FIFO's content; a wait that nobody came back to for another whole block has overrun */
    /* (only what is above the FIFO is lost: with a block under half the FIFO, 2 x beats can be reached with less than a FIFO) */
    if ((ours_codec.waiting && ours_codec.want == beats ? have >= 2ull * beats : true) && have > OURS_CODEC_FIFO) {
        uint64_t drop = have - OURS_CODEC_FIFO;

        ours_codec.lost += drop;
        ours_codec.gone += drop;
        have = OURS_CODEC_FIFO;
    }
    ours_codec.waiting = true;
    ours_codec.want = beats;
    if (have >= beats) {
        return true;
    }
    due = ours_codec.t0 + muldiv64(ours_codec.gone + beats, NANOSECONDS_PER_SECOND, ours_codec.per_s);
    if (ours_codec_produced(due) < ours_codec.gone + beats) {
        due++;
    }
    timer_mod(ours_codec.timer, due);
    return false;
}

static void ours_codec_due(void *opaque)
{
    best1700_dma_kick(ours_codec.dma);
}

static uint32_t ours_codec_pop(void)
{
    uint64_t frame;

    if (!ours_codec.on || !ours_codec.per_s || ours_codec_produced(ours_codec_now()) <= ours_codec.gone) {
        return 0;
    }
    if (ours_codec.waiting) {
        ours_codec.waiting = false;
        ours_codec.blocks++;
    }
    frame = ours_codec.gone++ / ours_codec.channels;
    ours_codec.taken++;
    return ours_codec.file && ours_codec.bits == 16 && frame < ours_codec.file_n ? (uint16_t)ours_codec.file[frame] : 0;
}

static void ours_codec_touch(hwaddr offset, bool write)
{
    if (!ours_codec.touched) {
        ours_codec.touched = true;
        fprintf(stderr, "ours-codec: first access t=%" PRId64 " ms +0x%x (HARNESS ASSUMPTIONS H100 to H104)\n",
                ours_codec_now() / 1000000, (unsigned)offset);
    }
    if (offset >= 0x800 && !(offset >= 0x4400 && offset < 0x6000) && ours_codec.strange < 8) {
        ours_codec.strange++;
        fprintf(stderr, "ours-codec: %s outside the known registers: +0x%x\n", write ? "write" : "read", (unsigned)offset);
    }
}

static uint64_t ours_codec_read(void *opaque, hwaddr offset, unsigned size)
{
    ours_codec_touch(offset, false);
    if ((offset & ~3u) == OURS_CODEC_PORT2) {
        return ours_codec_pop();
    }
    return (ours_codec.reg[offset / 4] >> (8 * (offset & 3))) & (size == 4 ? UINT32_MAX : (1u << (8 * size)) - 1);
}

static void ours_codec_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    uint32_t mask = (size == 4 ? UINT32_MAX : (1u << (8 * size)) - 1) << (8 * (offset & 3));
    uint32_t *r = &ours_codec.reg[offset / 4];
    bool on;

    ours_codec_touch(offset, true);
    *r = (*r & ~mask) | (((uint32_t)value << (8 * (offset & 3))) & mask);
    switch (offset & ~3u) {
    case OURS_CODEC_CTL2:
        on = (*r & 1) && (*r & (1u << 20));
        if (on && !ours_codec.on) {
            ours_codec_start("");
        } else if (!on && ours_codec.on) {
            ours_codec_stop("");
        }
        break;
    case OURS_CODEC_FIFO2:
        if (ours_codec.on && (*r & 0xff)) {
            ours_codec.gone = ours_codec_produced(ours_codec_now());
            ours_codec.waiting = false;
            best1700_dma_kick(ours_codec.dma);
        }
        break;
    case OURS_CODEC_MAIN:
        on = (*r & (1u << 1)) && (*r & (1u << 11));
        if (on != ours_codec.main_on) {
            ours_codec.main_on = on;
            fprintf(stderr, "ours-codec: main codec microphone %s t=%" PRId64 " ms (registers only: the sound processor would take"
                    " its samples, and it runs no programs here)\n", on ? "on" : "off", ours_codec_now() / 1000000);
        }
        break;
    }
}

static const MemoryRegionOps ours_codec_ops = {
    .read = ours_codec_read,
    .write = ours_codec_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* Machine reset: the chip loses everything. */
static void ours_codec_reset(void)
{
    if (ours_codec.on) {
        ours_codec_stop(" (reset)");
    }
    ours_codec.main_on = false;
    memset(ours_codec.reg, 0, sizeof(ours_codec.reg));
}

/* For the snapshot code: the chip's state is not in a snapshot. */
bool ours_codec_in_use(void);
bool ours_codec_in_use(void)
{
    return ours_codec.touched;
}

static void ours_codec_load_file(const char *name)
{
    FILE *f = fopen(name, "rb");
    long n = -1;
    uint8_t *b;
    int16_t *s;

    if (f && fseek(f, 0, SEEK_END) == 0) {
        n = ftell(f);
    }
    if (n <= 0 || n > (long)OURS_CODEC_FILE_MAX || (n & 1) || fseek(f, 0, SEEK_SET) != 0) {
        fprintf(stderr, "OURS_MIC_FILE: '%s' is missing, empty, over 256 MiB or not whole 16-bit samples\n", name);
        exit(1);
    }
    b = malloc(n);
    s = malloc(n);
    if (!b || !s || fread(b, 1, n, f) != (size_t)n) {
        fprintf(stderr, "OURS_MIC_FILE: cannot read '%s'\n", name);
        exit(1);
    }
    fclose(f);
    for (long i = 0; i < n / 2; i++) {
        s[i] = (int16_t)lduw_le_p(b + 2 * i);
    }
    free(b);
    ours_codec.file = s;
    ours_codec.file_n = n / 2;
    fprintf(stderr, "ours-codec: armed: microphone samples from OURS_MIC_FILE, %zu samples (H103)\n", ours_codec.file_n);
}

static void ours_codec_create(Object *owner, Best1700Dma *dma)
{
    const char *name = getenv("OURS_MIC_FILE");

    ours_codec.dma = dma;
    ours_codec.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ours_codec_due, NULL);
    memory_region_init_io(&ours_codec.io, owner, &ours_codec_ops, NULL, "best1700.ours-codec", OURS_CODEC_SIZE);
    if (name && *name) {
        ours_codec_load_file(name);
    }
}

#endif
