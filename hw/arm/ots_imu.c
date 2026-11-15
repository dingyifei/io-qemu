/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ots-imu: register-level IMU slave for the BTH-side I2C port 1 (emulator, host-only).
 * Written from the public datasheets and from observed register traffic. Nothing here is taken from vendor sources.
 * HARNESS ASSUMPTIONS (all of them):
 *   H1 the part is selectable: "st6b" answers WHO_AM_I 0x6B at 0x0F (a datasheet
 *      DSO32 says 0x6C), "dsv16x" answers 0x70, "icm45608" answers 0x81 at 0x72;
 *   H2 every write is stored and echoed (no register side effects, no soft-reset behaviour) and logged;
 *   H3 pointer auto-increments on both write and read (IF_INC set);
 *   H4 ICM REG_MISC2 (0x7F) reads with bit 0 (IREG_DONE) set so the indirect-register polls finish; INT1_STATUS0 (0x19) reads 0x80
 *      (RESET_DONE) so the soft-reset check passes;
 *   H5 without property samples=on the FIFO status registers read 0 (ST 0x3A/0x3B, ICM 0x12/0x13) and no interrupt line is driven;
 *   H6 (samples=on, ST parts only; ICM FIFO is not modelled) a FIFO of 7-byte words (tag, X, Y, Z little-endian int16) is filled by a
 *      virtual-clock timer at the faster of the two batch data rates in FIFO_CTRL3 (codes 1..7 = 12.5, 26, 52, 104, 208, 417, 833 Hz)
 *      while FIFO_CTRL4 mode is not bypass; the accel tag class is 0x10 and the gyro class 0x08 (counter in bits 2:1, parity in bit 0);
 *   H7 sample values are a fixed placeholder: accel (0, 0, 16393) and a gyro of a few LSB of deterministic wobble; the gyro stands for
 *      nothing physical. The accel Z value is 1 g at FS 00 (CTRL1_XL = 0x20): +-2 g on the DSR
 *      family, 0.061 mg/LSB (LSM6DSR DS11976 Rev 2 p.9 Table 2, p.51), so 1000 / 0.061 = 16393 LSB. The placeholder used to be
 *      (0, 0, 8192), labelled "1 g at the default 4 g range" (a DSO32 default); that is 0.4997 g at FS 00.
 *      OURS_IMU_ACCEL=0,0,8192 reproduces the old samples;
 *   H8 FIFO_STATUS1/2 (0x3A/0x3B) report the word count and the watermark flag (FIFO_CTRL1 + FIFO_CTRL2 bit 0); reads of 0x78..0x7E
 *      pop one word per pass and the pointer wraps from 0x7E to 0x78 (the real wrap is not in the datasheet text read);
 *   H9 INT1 follows (INT1_CTRL bit 3 FIFO_TH) and (words >= watermark); polarity from CTRL3_C bit 5 (H_LACTIVE); the level is driven
 *      into the board GPIO model pin irq-pin (default 17) through the qemu_irq named in property target.
 */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "migration/vmstate.h"

#define TYPE_OTS_IMU "ots-imu"
OBJECT_DECLARE_SIMPLE_TYPE(OtsImuState, OTS_IMU)
#define OTS_IMU_LOGCAP 3000

struct OtsImuState {
    I2CSlave parent_obj;
    char *part;
    uint8_t regs[256];
    uint8_t pointer;
    bool selected;
    unsigned logn;
    bool icm;
    /* H6..H9 */
    bool samples;
    DeviceState *target;
    uint32_t irq_pin;
    qemu_irq int1;
    int int1_level;                 /* last level driven, -1 = none yet */
    QEMUTimer *timer;
    bool timer_on;
    uint8_t fifo[512][7];
    unsigned fifo_head, fifo_count;
    uint8_t cur[7];
    unsigned cnt_xl, cnt_g;
    uint64_t sample_n, words_total, words_dropped, reads_total, bursts;
    unsigned burst_bytes;
    unsigned status_reads;
};

static void imu_log(OtsImuState *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void imu_log(OtsImuState *s, const char *fmt, ...)
{
    va_list ap;
    if (s->logn >= OTS_IMU_LOGCAP) { return; }
    s->logn++;
    fprintf(stderr, "ots-imu@0x%02x: t=%" PRId64 "ms ", I2C_SLAVE(s)->address, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000);
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}


static const double bdr_hz[8] = { 0, 12.5, 26, 52, 104, 208, 417, 833 };

static unsigned fifo_wtm(const OtsImuState *s) { return s->regs[0x07] | ((s->regs[0x08] & 1u) << 8); }

static void fifo_update_int(OtsImuState *s)
{
    bool th = (s->regs[0x0d] & 0x08) && fifo_wtm(s) && s->fifo_count >= fifo_wtm(s);
    bool active_low = s->regs[0x12] & 0x20;                /* H_LACTIVE */
    int level = active_low ? !th : th;
    if (!s->samples || !s->int1) { return; }
    if (level != s->int1_level) {
        s->int1_level = level;
        imu_log(s, "INT1 -> %d (words %u, wtm %u, active %s)", level, s->fifo_count, fifo_wtm(s), active_low ? "low" : "high");
        qemu_set_irq(s->int1, level);
    }
}

static void fifo_push(OtsImuState *s, unsigned sensor)
{
    uint8_t *w;
    int16_t x = 0, y = 0, z = 0;
    unsigned *cnt = sensor == 2 ? &s->cnt_xl : &s->cnt_g, tag;
    if (sensor == 2) {                                      /* H7 (placeholder accel; env OURS_IMU_ACCEL="x,y,z" overrides, harness variants) */
        static int16_t ax = 0, ay = 0, az = 16393; static bool parsed;
        if (!parsed) {
            const char *e = getenv("OURS_IMU_ACCEL");
            int px, py, pz;
            parsed = true;
            if (e && sscanf(e, "%d,%d,%d", &px, &py, &pz) == 3) { ax = (int16_t)px; ay = (int16_t)py; az = (int16_t)pz; }
        }
        x = ax; y = ay; z = az;
    }
    else { x = (int16_t)((s->sample_n % 5) - 2); y = (int16_t)((s->sample_n % 3) - 1); }
    tag = (sensor << 3) | ((*cnt & 3) << 1);
    tag |= __builtin_parity(tag);                           /* H6 parity: even number of ones over the byte */
    *cnt = (*cnt + 1) & 3;
    if (s->fifo_count == 512) { s->words_dropped++; return; }
    w = s->fifo[(s->fifo_head + s->fifo_count) % 512];
    w[0] = tag; w[1] = x & 0xff; w[2] = (x >> 8) & 0xff; w[3] = y & 0xff; w[4] = (y >> 8) & 0xff; w[5] = z & 0xff; w[6] = (z >> 8) & 0xff;
    s->fifo_count++;
    s->words_total++;
}

static unsigned fifo_rate_code(const OtsImuState *s)
{
    unsigned a = s->regs[0x09] & 0xf, g = s->regs[0x09] >> 4;
    return MAX(MIN(a, 7u), MIN(g, 7u));
}

static void fifo_timer_cb(void *opaque)
{
    OtsImuState *s = opaque;
    unsigned mode = s->regs[0x0a] & 7, a = s->regs[0x09] & 0xf, g = s->regs[0x09] >> 4, rate = fifo_rate_code(s);
    s->timer_on = false;
    if (mode == 0 || rate == 0) { return; }
    if (a) { fifo_push(s, 2); }
    if (g) { fifo_push(s, 1); }
    s->sample_n++;
    fifo_update_int(s);
    s->timer_on = true;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)(1e9 / bdr_hz[rate]));
}

/* Called after every register write: starts or stops sample generation and refreshes INT1. */
static void fifo_config_changed(OtsImuState *s)
{
    unsigned mode = s->regs[0x0a] & 7, rate = fifo_rate_code(s);
    if (!s->samples || s->icm) { return; }
    if (mode == 0 || rate == 0) {
        if (s->fifo_count) { imu_log(s, "FIFO off: dropped %u words (mode %u, BDR byte 0x%02x)", s->fifo_count, mode, s->regs[0x09]); }
        s->fifo_count = 0; s->fifo_head = 0;
        if (s->timer_on) { timer_del(s->timer); s->timer_on = false; }
    } else if (!s->timer_on) {
        imu_log(s, "FIFO on: mode %u BDR byte 0x%02x (%.1f Hz), watermark %u words, INT1_CTRL 0x%02x", mode, s->regs[0x09], bdr_hz[rate], fifo_wtm(s), s->regs[0x0d]);
        s->timer_on = true;
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)(1e9 / bdr_hz[rate]));
    }
    fifo_update_int(s);
}

static int imu_event(I2CSlave *dev, enum i2c_event event)
{
    OtsImuState *s = OTS_IMU(dev);
    if (event == I2C_START_SEND) {
        s->selected = false;
    }
    if (event == I2C_FINISH && s->burst_bytes) {
        if (s->bursts < 40) { imu_log(s, "read burst of %u bytes ended at reg 0x%02x (FIFO words left %u)", s->burst_bytes, s->pointer, s->fifo_count); }
        s->bursts++;
        s->burst_bytes = 0;
    }
    return 0;
}

static int imu_send(I2CSlave *dev, uint8_t data)
{
    OtsImuState *s = OTS_IMU(dev);
    uint8_t reg;
    if (!s->selected) {
        s->pointer = data;
        s->selected = true;
        return 0;
    }
    reg = s->pointer++;
    s->regs[reg] = data;                                  /* H2 */
    imu_log(s, "W 0x%02x = 0x%02x", reg, data);
    if (reg == 0x07 || reg == 0x08 || reg == 0x09 || reg == 0x0a || reg == 0x0d || reg == 0x12) { fifo_config_changed(s); }
    return 0;
}

static uint8_t imu_recv(I2CSlave *dev)
{
    OtsImuState *s = OTS_IMU(dev);
    uint8_t reg = s->pointer++, v = s->regs[reg];
    bool quiet = false;

    if (s->icm) {
        if (reg == 0x7f) { v |= 0x01; }                   /* H4 */
        quiet = (reg == 0x7f || reg == 0x12 || reg == 0x13 || reg == 0x14);
    } else {
        quiet = (reg == 0x3a || reg == 0x3b || reg == 0x1e || reg == 0x78);   /* status/FIFO polls, H5 */
        if (s->samples) {
            if (reg == 0x3a) { v = s->fifo_count & 0xff; s->status_reads++; }
            else if (reg == 0x3b) {
                v = (s->fifo_count >> 8) & 3;
                if (fifo_wtm(s) && s->fifo_count >= fifo_wtm(s)) { v |= 0x80; }
                if (s->fifo_count == 512) { v |= 0x40; }
            } else if (reg >= 0x78 && reg <= 0x7e) {
                if (reg == 0x78) {
                    if (s->fifo_count) {
                        memcpy(s->cur, s->fifo[s->fifo_head], 7);
                        s->fifo_head = (s->fifo_head + 1) % 512;
                        s->fifo_count--;
                    } else {
                        memset(s->cur, 0, 7);
                    }
                }
                v = s->cur[reg - 0x78];
                s->pointer = (reg == 0x7e) ? 0x78 : s->pointer;          /* H8 wrap */
                s->reads_total++;
                s->burst_bytes++;
                if (reg == 0x7e) { fifo_update_int(s); }
                quiet = true;
            }
        }
    }
    if (!quiet) {
        imu_log(s, "R 0x%02x -> 0x%02x", reg, v);
    }
    return v;
}

static void imu_realize(DeviceState *dev, Error **errp)
{
    OtsImuState *s = OTS_IMU(dev);
    const char *p = s->part ? s->part : "st6b";

    if (!strcmp(p, "st6c")) {
        s->regs[0x0f] = 0x6c; s->regs[0x12] = 0x04;      /* H16 probe case: the LSM6DSO32 datasheet WHO_AM_I value, 0x6C; st6b (0x6B) is the default part */
    } else if (!strcmp(p, "st6b")) {
        s->regs[0x0f] = 0x6b; s->regs[0x12] = 0x04;
    } else if (!strcmp(p, "dsv16x")) {
        s->regs[0x0f] = 0x70; s->regs[0x12] = 0x04;
    } else if (!strcmp(p, "icm45608")) {
        s->icm = true;
        s->regs[0x72] = 0x81; s->regs[0x19] = 0x80;
    } else {
        error_setg(errp, "ots-imu: part must be st6c, st6b, dsv16x or icm45608");
        return;
    }
    /* HARNESS (probe aid): OURS_IMU_SEED="0x10=0xa0,0x11=0xa0,0x19=0x20" overrides reset values after the part defaults. */
    {
        const char *e = getenv("OURS_IMU_SEED");
        char *copy = e ? g_strdup(e) : NULL, *save = NULL, *tok;
        for (char *q = copy; copy && (tok = strtok_r(q, ",", &save)); q = NULL) {
            unsigned r, v;
            if (sscanf(tok, "%x=%x", &r, &v) == 2 && r < 256) {
                s->regs[r] = v;
                imu_log(s, "seed reg 0x%02x = 0x%02x (HARNESS probe aid)", r, v);
            }
        }
        g_free(copy);
    }
    if (s->samples) {
        if (s->icm) {
            error_setg(errp, "ots-imu: samples=on is modelled for the ST parts only (H6)");
            return;
        }
        qdev_init_gpio_out(dev, &s->int1, 1);
        s->int1_level = -1;
        s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fifo_timer_cb, s);
        if (s->target) {
            qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in_named(s->target, "input", s->irq_pin));
        }
        qemu_set_irq(s->int1, 1);                       /* idle: inactive for an active-low line */
        s->int1_level = 1;
        imu_log(s, "samples on: INT1 on GPIO pin %u (HARNESS H6..H9)", s->irq_pin);
    }
    imu_log(s, "realized, part %s (HARNESS ASSUMPTION H18, H2..H9, see ots_imu.c)", p);
}

static Property imu_props[] = {
    DEFINE_PROP_STRING("part", OtsImuState, part),
    DEFINE_PROP_BOOL("samples", OtsImuState, samples, false),
    DEFINE_PROP_UINT32("irq-pin", OtsImuState, irq_pin, 17),
    DEFINE_PROP_LINK("target", OtsImuState, target, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription vmstate_imu = { .name = TYPE_OTS_IMU, .unmigratable = true };

static void imu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    dc->desc = "IMU register-level model (HARNESS ASSUMPTION H18, H2..H9)";
    dc->realize = imu_realize;
    dc->vmsd = s4_enabled() ? NULL : &vmstate_imu; /* S4: the test devices are saved by the s4 section */
    device_class_set_props(dc, imu_props);
    ic->event = imu_event;
    ic->send = imu_send;
    ic->recv = imu_recv;
}

static const TypeInfo imu_info = {
    .name = TYPE_OTS_IMU,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(OtsImuState),
    .class_init = imu_class_init,
};

static void imu_register_types(void) { type_register_static(&imu_info); }
type_init(imu_register_types)

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_ots_imu.inc"
