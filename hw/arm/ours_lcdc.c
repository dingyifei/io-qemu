/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours_lcdc: our own LCDC model for the BES LCDC at 0x401c0000 (display).
 *
 * Clean-room: written from observed accesses to the block (emulator run logs) and from our own notes on the display path.  Nothing here is taken from
 * the third-party miband/miwear LCDC models or from vendor headers.  Names of registers
 * below are only offsets.
 *
 * Step S1/S2 scope:
 *  - plain 32-bit register store over a 0x400 window,
 *  - full access trace (seq, pc, R/W, offset, size, value) to $OURS_LCDC_TRACE,
 *  - panel command path: a store to +0x280 with bits 1:0 set triggers a command;
 *    command byte = +0x284 & 0xff, parameter count n = ((ctrl & ~3) + 16) / 128
 *    (ctrl = 1 means "command only"), parameter bytes MSB first from +0x288..
 *    [the count rule is an inference checked against the trace];
 *    status bit 18 (+0x1c4) is set at once (HARNESS ASSUMPTION: instant completion);
 *    IRQ = status & enable(+0x1c0), line given by the machine,
 *  - the panel is a small register file (see ours_panel below).
 * Frames, CS routing and PNG output come in later steps.
 */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "qemu/timer.h"
#include "exec/memory.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "ours_regstub.h"
#include "best1700_gpio.h"
#include "ui/console.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "miband_keyboard.h"
#include "ours_live.h"

#define LCDC_WINDOW 0x400
#define LCDC_ENABLE 0x1c0
#define LCDC_STATUS 0x1c4
#define LCDC_CMD_CTRL 0x280
#define LCDC_CMD_WORD 0x284
#define LCDC_CMD_DATA 0x288
#define ST_CMD_DONE (1u << 18)
#define TRACE_MAX 400000
#define L1_SRC 0x0c0
#define L1_STRIDE 0x0e0
#define L1_SIZE 0x0ec
#define FRAME_START 0x224
#define ROW_BYTES 270   /* 90 px * 3 bytes = 540 four-bit samples */
#define MAX_ROWS 280
/*
 * Frame-log cap.  The default is MAX_FRAMES (500): with OURS_LCDC_OUT set, nothing is written for a frame whose
 * number is above the cap (no picture, no frames-index line); the frame number itself keeps counting.  The variable
 * OURS_LCDC_MAX_FRAMES changes the cap, and only matters when OURS_LCDC_OUT is set:
 *   unset or empty   -> 500 (exactly the behaviour without the variable);
 *   decimal N >= 1   -> cap N;
 *   0                -> no cap (disk use is the caller's problem);
 *   anything else (not a plain decimal number, negative, trailing junk, larger than 2^31-1)
 *                    -> one warning line on stderr, then 500.
 * It is read once at device creation.  Nothing guest-visible depends on it.
 */
#define MAX_FRAMES 500
#define MAX_FRAMES_ENV "OURS_LCDC_MAX_FRAMES"
/*
 * The parsed cap (0 = no cap) is a file-level variable and not a member of OursLcdc, to keep this change to this one file.
 * OursLcdc is covered by the generated snapshot tables (s4_tables.inc, s4_asserts_ours_lcdc.inc).  OBS: a member placed
 * before "frames" moves its offset and fails the offset assert at s4_asserts_ours_lcdc.inc:17 (seen in the first build
 * attempt, 1916 != 1912).  INF, not compiled: a member after "zoom" would sit in the tail padding of the 1968-byte struct
 * (zoom is at 1956) and keep sizeof and every asserted offset, but it would still change the layout input that the S5
 * table gate (check_tables.sh) hashes, so the gate would call the tables stale until they are regenerated.  There is one
 * LCDC per machine, the value is set once at device creation and never changes, and it is not guest state.
 */
static unsigned lcdc_max_frames = MAX_FRAMES;
#define PANEL_H 280     /* panel height in rows; partial flushes carry a row window (start .. end) */
/*
 * Panel chip selects: GPIO 0x30 (48) is driven low
 * for selector 0 and 0x37 (55) for selector 1, in software around each transaction.  We
 * sample the GPIO model's pin level at each panel command and frame start: panel n is
 * selected while its pin is low (both low = broadcast).  The routing itself is a HARNESS
 * ASSUMPTION about the board (which panel hangs off which pin; both selectable at
 * once = broadcast).
 */
#define CS_PIN0 48
#define CS_PIN1 55
#define N_PANELS 2
/*
 * Frame done: bit 20 AND any of
 * bits 31,30,27,26,14,11,10 of +0x1c4.  Which qualifier bit the hardware sets is UNKNOWN:
 * HARNESS ASSUMPTION, we set all seven.
 */
#define ST_FRAME_DONE (0x00100000u | 0xcc004c00u)

typedef struct OursLcdc {
    MemoryRegion mr;
    uint32_t regs[LCDC_WINDOW / 4];
    qemu_irq irq;
    FILE *trace;
    unsigned long seq;
    unsigned long cmd_count;
    uint8_t panel_reg[N_PANELS][256];
    /* Row window of the last 0x2a address-set command per panel (start/end, panel rows),
     * and a persistent 280-row grayscale canvas per panel that partial flushes paint into. */
    int win_start[N_PANELS], win_end[N_PANELS];
    uint8_t *canvas[N_PANELS];
    Best1700GpioState *gpio;
    unsigned long unrouted_cmds;
    FILE *index;
    AddressSpace *as;
    char *outdir;
    unsigned frames;
    QEMUTimer *done_timer;
    int64_t frame_ns;
    /* Live window (env OURS_LCDC_WINDOW=1): a read-only console fed from the canvases below; no register, IRQ or timer is touched. */
    QemuConsole *con;
    DisplaySurface *ds;
    unsigned wpanels, zoom;
} OursLcdc;

static uint32_t cur_pc(void)
{
    if (current_cpu) {
        return ARM_CPU(current_cpu)->env.regs[15];
    }
    return 0;
}

static void lcdc_update_irq(OursLcdc *s)
{
    if (s->irq) {
        qemu_set_irq(s->irq, !!(s->regs[LCDC_STATUS / 4] & s->regs[LCDC_ENABLE / 4]));
    }
}

/* Bit n set = panel n selected (its CS pin is low).  Undriven pins read high, as in the model. */
static unsigned lcdc_cs_mask(OursLcdc *s)
{
    unsigned mask = 0;
    static const unsigned pins[N_PANELS] = { CS_PIN0, CS_PIN1 };
    unsigned i;

    if (!s->gpio) {
        return 0;
    }
    for (i = 0; i < N_PANELS; i++) {
        Best1700GpioBank *b = &s->gpio->bank[pins[i] / 32];
        uint32_t levels = b->output | ~b->direction;

        if (!((levels >> (pins[i] % 32)) & 1)) {
            mask |= 1u << i;
        }
    }
    return mask;
}

static void lcdc_trace(OursLcdc *s, bool write, hwaddr off, unsigned size, uint64_t v)
{
    if (s->trace && s->seq < TRACE_MAX) {
        fprintf(s->trace, "%lu\t%" PRId64 "\t0x%08x\t%c\t0x%03" HWADDR_PRIx "\t%u\t0x%08" PRIx64 "\n",
                s->seq, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), cur_pc(), write ? 'W' : 'R', off, size, v);
    }
    s->seq++;
}

/* Panel command: 0x18 reg write (reg, value), 0x19 reg read (reg), 0x02 row data. */
static void lcdc_command(OursLcdc *s, uint32_t ctrl)
{
    uint32_t word = s->regs[LCDC_CMD_WORD / 4];
    uint8_t cmd = word & 0xff;
    unsigned n = (ctrl & ~3u) ? ((ctrl & ~3u) + 16) / 128 : 0;
    uint8_t p[32];
    unsigned i;

    if (n > 32) {
        n = 32;
    }
    for (i = 0; i < n; i++) {
        p[i] = s->regs[(LCDC_CMD_DATA / 4) + i / 4] >> (24 - 8 * (i % 4));
    }
    s->cmd_count++;
    if (s->cmd_count <= 400) {
        char hex[100] = "";

        for (i = 0; i < n && i < 16; i++) {
            snprintf(hex + strlen(hex), sizeof(hex) - strlen(hex), "%02x ", p[i]);
        }
        qemu_log_mask(LOG_UNIMP,
                      "ours-lcdc cmd#%lu word=0x%08x cmd=0x%02x ctrl=0x%x n=%u params=%s\n",
                      s->cmd_count, word, cmd, ctrl, n, hex);
    }
    {
        unsigned cs = lcdc_cs_mask(s), i;

        if (s->cmd_count <= 400) {
            qemu_log_mask(LOG_UNIMP, "ours-lcdc cmd#%lu cs_mask=%u\n", s->cmd_count, cs);
        }
        if (!cs) {
            s->unrouted_cmds++;
        }
        /* Row window: cmd 0x02 with params 00 2a 00 <start BE16> <end BE16> (seen as
         * 00 2a 00 00 3c 01 17 = rows 60..279 for a 220-row partial flush).  The 0x2a
         * reading is INFERRED from the traffic (full flush 0..279, partial 60..279). */
        if (cmd == 0x02 && n >= 7 && p[0] == 0x00 && p[1] == 0x2a && p[2] == 0x00) {
            for (i = 0; i < N_PANELS; i++) {
                if (cs & (1u << i)) {
                    s->win_start[i] = (p[3] << 8) | p[4];
                    s->win_end[i] = (p[5] << 8) | p[6];
                }
            }
        }
        if (cmd == 0x18 && n >= 2) {
            for (i = 0; i < N_PANELS; i++) {
                if (cs & (1u << i)) {
                    s->panel_reg[i][p[0]] = p[1];
                }
            }
        }
    }
    /* HARNESS ASSUMPTION: the transfer completes at once. */
    s->regs[LCDC_STATUS / 4] |= ST_CMD_DONE;
    lcdc_update_irq(s);
}


/* ---- minimal PNG writer: 8-bit grayscale, stored (uncompressed) deflate, our own code ---- */
static uint32_t crc_table[256];

static void crc_init(void)
{
    uint32_t n, k, c;

    if (crc_table[1]) {
        return;
    }
    for (n = 0; n < 256; n++) {
        c = n;
        for (k = 0; k < 8; k++) {
            c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
        }
        crc_table[n] = c;
    }
}

static uint32_t crc_update(uint32_t crc, const uint8_t *b, size_t n)
{
    while (n--) {
        crc = crc_table[(crc ^ *b++) & 0xff] ^ (crc >> 8);
    }
    return crc;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t hdr[8], tail[4];
    uint32_t crc;

    put32(hdr, len);
    memcpy(hdr + 4, type, 4);
    fwrite(hdr, 1, 8, f);
    if (len) {
        fwrite(data, 1, len, f);
    }
    crc = crc_update(0xffffffffu, (const uint8_t *)type, 4);
    crc = crc_update(crc, data, len);
    put32(tail, ~crc);
    fwrite(tail, 1, 4, f);
}

static bool png_write_gray(const char *path, const uint8_t *px, unsigned w, unsigned h)
{
    size_t raw_len = (size_t)(w + 1) * h, pos = 0, nblk;
    uint8_t *raw = g_malloc(raw_len), *z, ihdr[13];
    size_t zlen, zp = 0;
    uint32_t a = 1, b = 0, i;
    FILE *f;
    bool ok;

    crc_init();
    for (i = 0; i < h; i++) {
        raw[(size_t)i * (w + 1)] = 0;
        memcpy(raw + (size_t)i * (w + 1) + 1, px + (size_t)i * w, w);
    }
    nblk = (raw_len + 65534) / 65535;
    zlen = 2 + raw_len + nblk * 5 + 4;
    z = g_malloc(zlen);
    z[zp++] = 0x78; z[zp++] = 0x01;
    while (pos < raw_len) {
        size_t n = MIN(raw_len - pos, 65535);

        z[zp++] = (pos + n == raw_len) ? 1 : 0;
        z[zp++] = n & 0xff; z[zp++] = n >> 8;
        z[zp++] = ~n & 0xff; z[zp++] = (~n >> 8) & 0xff;
        memcpy(z + zp, raw + pos, n);
        zp += n; pos += n;
    }
    for (pos = 0; pos < raw_len; pos++) {
        a = (a + raw[pos]) % 65521;
        b = (b + a) % 65521;
    }
    put32(z + zp, (b << 16) | a);
    zp += 4;
    put32(ihdr, w); put32(ihdr + 4, h);
    ihdr[8] = 8; ihdr[9] = 0; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    f = fopen(path, "wb");
    if (!f) {
        g_free(raw); g_free(z);
        return false;
    }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, zp);
    png_chunk(f, "IEND", NULL, 0);
    ok = !ferror(f);
    if (fclose(f) != 0) {
        ok = false;
    }
    g_free(raw); g_free(z);
    return ok;
}

/* A frame or index file could not be written (folder gone, disk full): say so once, with the file name; the run goes on. */
static void lcdc_out_failed(const char *path)
{
    static bool reported;

    if (!reported) {
        reported = true;
        error_report("ours-lcdc: cannot write '%s' (%s); later write failures are not reported", path, strerror(errno));
    }
}

/* Write a raw frame file; false on any failure. */
static bool lcdc_write_raw(const char *path, const uint8_t *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    bool ok;

    if (!f) {
        return false;
    }
    ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) {
        ok = false;
    }
    return ok;
}

/* ---- live window (HARNESS ASSUMPTION: display only, keys feed the knob/crown models through ours_live.h) ---- */
static void win_present(OursLcdc *s)
{
    unsigned z = s->zoom, np = s->wpanels, W = 540 * np * z, H = PANEL_H * z, x, y;
    uint32_t *d;
    unsigned stride;

    if (!s->con || !s->ds) {
        return;
    }
    d = surface_data(s->ds);
    stride = surface_stride(s->ds) / 4;
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            unsigned pi = x / (540 * z), px = (x % (540 * z)) / z, py = y / z;
            uint8_t v = 0;

            if (pi < np && s->canvas[pi] && px < 540) {
                v = s->canvas[pi][(size_t)py * 540 + px];
            }
            d[(size_t)y * stride + x] = 0xff000000u | (v * 0x010101u);
        }
    }
    dpy_gfx_update(s->con, 0, 0, W, H);
}

static void win_invalidate(void *opaque)
{
    win_present(opaque);
}

static void win_gfx_update(void *opaque)
{
}

static const GraphicHwOps win_ops = {
    .invalidate = win_invalidate,
    .gfx_update = win_gfx_update,
};

static bool win_keys[Q_KEY_CODE__MAX];

static void win_key_left(DeviceState *dev, bool down)
{
    if (down && !win_keys[Q_KEY_CODE_LEFT]) { ours_knob_live_step(-1); }
    win_keys[Q_KEY_CODE_LEFT] = down;
}

static void win_key_right(DeviceState *dev, bool down)
{
    if (down && !win_keys[Q_KEY_CODE_RIGHT]) { ours_knob_live_step(+1); }
    win_keys[Q_KEY_CODE_RIGHT] = down;
}

static void win_key_enter(DeviceState *dev, bool down)
{
    if (down != win_keys[Q_KEY_CODE_RET]) { ours_crown_live(down); }
    win_keys[Q_KEY_CODE_RET] = down;
}

static void win_init(OursLcdc *s)
{
    const char *e = getenv("OURS_LCDC_WINDOW_PANELS"), *z = getenv("OURS_LCDC_WINDOW_ZOOM");
    DeviceState *cookie = (DeviceState *)&win_keys[Q_KEY_CODE_LEFT];   /* identity cookies for the keyboard bridge; never dereferenced */

    s->wpanels = (e && atoi(e) == 2) ? 2 : 1;
    s->zoom = (z && atoi(z) >= 1 && atoi(z) <= 4) ? atoi(z) : 2;
    s->con = graphic_console_init(NULL, 0, &win_ops, s);
    s->ds = qemu_create_displaysurface(540 * s->wpanels * s->zoom, PANEL_H * s->zoom);
    dpy_gfx_replace_surface(s->con, s->ds);
    /* the stock-model display bridge console is index 0 and active by default (480x480); show ours instead */
    console_select(qemu_console_get_index(s->con));
    miband_keyboard_register(cookie, Q_KEY_CODE_LEFT, win_key_left, &error_warn);
    miband_keyboard_register((DeviceState *)&win_keys[Q_KEY_CODE_RIGHT], Q_KEY_CODE_RIGHT, win_key_right, &error_warn);
    miband_keyboard_register((DeviceState *)&win_keys[Q_KEY_CODE_RET], Q_KEY_CODE_RET, win_key_enter, &error_warn);
    miband_keyboard_register((DeviceState *)&win_keys[Q_KEY_CODE_KP_ENTER], Q_KEY_CODE_KP_ENTER, win_key_enter, &error_warn);
    fprintf(stderr, "ours-lcdc: live window on (%u panel(s), zoom %u). Keys: Left/Right = knob step, Enter = crown (held = hold). "
            "HARNESS ASSUMPTION H48: press stretch 150 ms, auto-release 2.5 s, 5th press in 15 s dropped (virtual time)\n",
            s->wpanels, s->zoom);
}


/*
 * Frame start (+0x224 bit 0).  The AP has set layer 1 (+0x0c0 source, +0x0e0 stride,
 * +0x0ec size = w | h << 16).  We read `h` rows of 270 bytes at stride from the source
 * through the AP's address space, treat each row as 540 four-bit samples, first sample
 * in the high nibble, and dump a 540 x h grayscale PNG (nibble * 17) plus the
 * raw rows.  HARNESS ASSUMPTION: the fetch happens at once at the trigger.
 */
static void lcdc_frame(OursLcdc *s)
{
    uint32_t src = s->regs[L1_SRC / 4], stride = s->regs[L1_STRIDE / 4] & 0xffff;
    uint32_t size = s->regs[L1_SIZE / 4];
    unsigned w = size & 0xfff, h = (size >> 16) & 0xfff, y, x;
    uint8_t *raw, *gray;
    MemTxResult r = MEMTX_OK;
    char path[512];
    unsigned n = ++s->frames;

    qemu_log_mask(LOG_UNIMP, "ours-lcdc frame#%u start src=0x%08x stride=%u w=%u h=%u\n",
                  n, src, stride, w, h);
    if ((!s->outdir && !s->con) || (s->outdir && lcdc_max_frames && n > lcdc_max_frames) ||
        !s->as || h == 0 || h > MAX_ROWS || w * 3 > ROW_BYTES || stride < ROW_BYTES) {
        return;
    }
    raw = g_malloc0((size_t)ROW_BYTES * h);
    for (y = 0; y < h && r == MEMTX_OK; y++) {
        r = address_space_read(s->as, src + (uint64_t)stride * y, MEMTXATTRS_UNSPECIFIED,
                               raw + (size_t)ROW_BYTES * y, w * 3);
    }
    if (r != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "ours-lcdc frame#%u: source read failed at row %u\n", n, y);
        g_free(raw);
        return;
    }
    gray = g_malloc((size_t)ROW_BYTES * 2 * h);
    for (y = 0; y < h; y++) {
        for (x = 0; x < ROW_BYTES; x++) {
            uint8_t v = raw[(size_t)ROW_BYTES * y + x];

            gray[(size_t)y * ROW_BYTES * 2 + 2 * x] = (v >> 4) * 17;
            gray[(size_t)y * ROW_BYTES * 2 + 2 * x + 1] = (v & 15) * 17;
        }
    }
    if (s->outdir) {
        snprintf(path, sizeof(path), "%s/lcdc-frame-%03u.png", s->outdir, n);
        if (!png_write_gray(path, gray, ROW_BYTES * 2, h)) {
            lcdc_out_failed(path);
        }
    }
    snprintf(path, sizeof(path), "%s/lcdc-frame-%03u.bin", s->outdir ? s->outdir : ".", n);
    if (s->outdir && !lcdc_write_raw(path, raw, (size_t)ROW_BYTES * h)) {
        lcdc_out_failed(path);
    }
    {
        unsigned cs = lcdc_cs_mask(s), i;

        /* Per-panel copies: the raw packed rows the AP sent while that panel's CS was low.
         * No mirror/offset/brightness transform is applied (their effect is not modelled);
         * the panel registers are recorded in the index instead. */
        for (i = 0; i < N_PANELS; i++) {
            if (!(cs & (1u << i))) {
                continue;
            }
            if (s->outdir) {
                snprintf(path, sizeof(path), "%s/lcdc-frame-%03u-p%u.png", s->outdir, n, i);
                if (!png_write_gray(path, gray, ROW_BYTES * 2, h)) {
                    lcdc_out_failed(path);
                }
            }
            /* Placed composite: paint the h source rows into this panel's persistent 280-row
             * canvas at the window start (default 0), then write the whole canvas.  Rows
             * outside the window keep what earlier flushes painted (black before the first). */
            {
                int st = s->win_start[i], yy;
                size_t rb = (size_t)ROW_BYTES * 2;

                if (!s->canvas[i]) {
                    s->canvas[i] = g_malloc0(rb * PANEL_H);
                }
                if (s->win_end[i] && s->win_end[i] - st + 1 != (int)h) {
                    qemu_log_mask(LOG_UNIMP, "ours-lcdc frame#%u p%u: window %d..%d (%d rows) != h=%u\n",
                                  n, i, st, s->win_end[i], s->win_end[i] - st + 1, h);
                }
                for (yy = 0; yy < (int)h; yy++) {
                    if (st + yy >= 0 && st + yy < PANEL_H) {
                        memcpy(s->canvas[i] + rb * (st + yy), gray + rb * yy, rb);
                    }
                }
                if (s->outdir) {
                    snprintf(path, sizeof(path), "%s/lcdc-panel-%03u-p%u.png", s->outdir, n, i);
                    if (!png_write_gray(path, s->canvas[i], rb, PANEL_H)) {
                        lcdc_out_failed(path);
                    }
                }
            }
            snprintf(path, sizeof(path), "%s/lcdc-frame-%03u-p%u.bin", s->outdir ? s->outdir : ".", n, i);
            if (s->outdir && !lcdc_write_raw(path, raw, (size_t)ROW_BYTES * h)) {
                lcdc_out_failed(path);
            }
        }
        if (s->index) {
            fprintf(s->index, "%u\t%" PRId64 "\t%u\t%u\t%02x %02x %02x %02x\t%02x %02x %02x %02x\t%d\t%d\n", n,
                    qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), cs, h,
                    s->panel_reg[0][0x3e], s->panel_reg[0][0x36], s->panel_reg[0][0x17],
                    s->panel_reg[0][0x0b],
                    s->panel_reg[1][0x3e], s->panel_reg[1][0x36], s->panel_reg[1][0x17],
                    s->panel_reg[1][0x0b], s->win_start[0], s->win_start[1]);
            fflush(s->index);
        }
        qemu_log_mask(LOG_UNIMP, "ours-lcdc frame#%u cs_mask=%u\n", n, cs);
    }
    win_present(s);
    g_free(raw);
    g_free(gray);
}

static void lcdc_frame_done(void *opaque)
{
    OursLcdc *s = opaque;

    s->regs[LCDC_STATUS / 4] |= ST_FRAME_DONE;
    lcdc_update_irq(s);
}

static uint64_t lcdc_read(void *opaque, hwaddr off, unsigned size)
{
    OursLcdc *s = opaque;
    uint32_t v = s->regs[(off & (LCDC_WINDOW - 1)) / 4];

    lcdc_trace(s, false, off, size, v);
    return v;
}

static void lcdc_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    OursLcdc *s = opaque;
    unsigned idx = (off & (LCDC_WINDOW - 1)) / 4;

    lcdc_trace(s, true, off, size, value);
    s->regs[idx] = (uint32_t)value;
    if (off == LCDC_CMD_CTRL && (value & 3)) {
        lcdc_command(s, (uint32_t)value);
    } else if (off == FRAME_START && (value & 1)) {
        lcdc_frame(s);
        ours_scn_frame(s->frames);      /* scenario trigger: frame number s->frames has started */
        /* HARNESS ASSUMPTION: transfer time is a fixed virtual delay (OURS_LCDC_FRAME_US). */
        timer_mod(s->done_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->frame_ns);
    } else if (off == LCDC_STATUS || off == LCDC_ENABLE) {
        lcdc_update_irq(s);
    }
}

static const MemoryRegionOps lcdc_ops = {
    .read = lcdc_read,
    .write = lcdc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* S4 (EMU-ONLY): the persistent per-panel canvases are heap data behind pointers; the rest of OursLcdc is in the generated table. */
static void ours_lcdc_s4_xfer(S4IO *io, void *opaque)
{
    OursLcdc *s = opaque;
    size_t sz = (size_t)ROW_BYTES * 2 * PANEL_H;

    for (unsigned i = 0; i < N_PANELS; i++) {
        uint8_t have = s->canvas[i] != NULL;
        s4_xfer(io, &have, 1);
        if (have) {
            if (!s->canvas[i]) {
                s->canvas[i] = g_malloc0(sz);
            }
            s4_xfer(io, s->canvas[i], sz);
        }
    }
}

/* Parse OURS_LCDC_MAX_FRAMES (see MAX_FRAMES above); returns the cap, 0 meaning no cap. */
static unsigned lcdc_max_frames_from_env(void)
{
    const char *v = getenv(MAX_FRAMES_ENV);
    char *end = NULL;
    unsigned long long n = 0;
    bool ok;

    if (!v || !*v) {
        return MAX_FRAMES;
    }
    /* plain decimal digits only: no sign, no blank, no hex, no trailing junk */
    ok = true;
    for (const char *c = v; *c; c++) {
        if (*c < '0' || *c > '9') {
            ok = false;
            break;
        }
    }
    if (ok) {
        errno = 0;
        n = strtoull(v, &end, 10);
        ok = errno == 0 && end && !*end && n <= 0x7fffffffULL;
    }
    if (!ok) {
        fprintf(stderr, "ours-lcdc: invalid %s='%s' (want a plain decimal number from 0 to 2147483647; 0 = no cap), using %d\n",
                MAX_FRAMES_ENV, v, MAX_FRAMES);
        return MAX_FRAMES;
    }
    return (unsigned)n;
}

/* Map our LCDC over `space` at base (priority above the stock-model region).
 * Returns false when OURS_LCDC is not set. */
bool ours_lcdc_create(MemoryRegion *space, AddressSpace *as, hwaddr base, qemu_irq irq,
                      Best1700GpioState *gpio)
{
    OursLcdc *s;
    const char *tr;

    if (!getenv("OURS_LCDC")) {
        return false;
    }
    s = g_new0(OursLcdc, 1);
    s->irq = irq;
    s->as = as;
    s->gpio = gpio;
    s->frame_ns = (getenv("OURS_LCDC_FRAME_US") ? atoi(getenv("OURS_LCDC_FRAME_US")) : 8000) * 1000LL;
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lcdc_frame_done, s);
    if (getenv("OURS_LCDC_OUT") && *getenv("OURS_LCDC_OUT")) {
        struct stat st;

        s->outdir = g_strdup(getenv("OURS_LCDC_OUT"));
        if (stat(s->outdir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            error_report("OURS_LCDC_OUT: '%s' is not an existing folder; create it first", s->outdir);
            exit(1);
        }
        if (access(s->outdir, W_OK | X_OK) != 0) {
            error_report("OURS_LCDC_OUT: the folder '%s' is not writable", s->outdir);
            exit(1);
        }
        lcdc_max_frames = lcdc_max_frames_from_env();
    }
    s->panel_reg[0][0x34] = s->panel_reg[1][0x34] = 0x87; /* panel register 0x34 reads 0x87 */
    if (s->outdir) {
        char *ip = g_strdup_printf("%s/frames-index.tsv", s->outdir);

        s->index = fopen(ip, "w");
        if (!s->index) {
            error_report("OURS_LCDC_OUT: cannot create '%s': %s", ip, strerror(errno));
            exit(1);
        }
        g_free(ip);
        if (s->index) {
            fprintf(s->index, "frame\tvirtual_ms\tcs_mask\trows\tp0 reg3e,36,17,0b\tp1 reg3e,36,17,0b\n");
        }
    }
    tr = getenv("OURS_LCDC_TRACE");
    if (tr && *tr) {
        s->trace = fopen(tr, "w");
        if (s->trace) {
            setvbuf(s->trace, NULL, _IOLBF, 0);
        }
    }
    if (getenv("OURS_LCDC_WINDOW")) {
        win_init(s);
    }
    s4_register_lcdc_obj(s, sizeof(*s));
    s4_register("ours-lcdc-canvas", ours_lcdc_s4_xfer, s);
    memory_region_init_io(&s->mr, NULL, &lcdc_ops, s, "ours-lcdc", LCDC_WINDOW);
    memory_region_add_subregion_overlap(space, base, &s->mr, 7);
    fprintf(stderr, "ours-lcdc: mapped at 0x%" HWADDR_PRIx " (own model; instant command completion is a HARNESS ASSUMPTION H31)\n",
            base);
    return true;
}

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_ours_lcdc.inc"
