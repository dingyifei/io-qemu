/* MAX17335-family battery gauge model (main slave 0x36, extended slave 0x0b), fixed scenario from env.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION model, not a device observation. 16-bit little-endian registers; write transaction = index byte, then low, high;
 * read transaction = (index byte write, repeated start) low, high of the addressed register. No auto-increment, no write
 * protection, everything not listed is plain storage defaulting to 0. Nothing asserts a fault or a charge source ("charging"
 * is never implied: Status/ChgStat stay 0).
 * Env (all read at realize; the whole model exists only when OURS_BATT is set, see best1700.c):
 *   OURS_BATT_SOC_PCT   UI percent 1..100, default 80 (raw 0 would publish level 1, never 0)
 *   OURS_BATT_VOLT_MV   3300..4350, default 3980
 *   OURS_BATT_TEMP_DECIC -100..500, default 250 */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"

#define TYPE_MAX17335 "max17335"
OBJECT_DECLARE_SIMPLE_TYPE(Max17335State, MAX17335)

struct Max17335State {
    I2CSlave parent_obj;
    uint16_t regs[256];
    uint8_t index, wphase, rphase, lo;
    bool have_index;
    unsigned logn;
};

static void mx_log(Max17335State *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void mx_log(Max17335State *s, const char *fmt, ...)
{
    va_list ap;
    if (s->logn >= 400) { return; }
    s->logn++;
    fprintf(stderr, "max17335@0x%02x: ", I2C_SLAVE(s)->address);
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}

static int env_int(const char *n, int def, int lo, int hi)
{
    const char *e = getenv(n);
    int v = e ? atoi(e) : def;
    return v < lo ? lo : (v > hi ? hi : v);
}

static int mx_event(I2CSlave *dev, enum i2c_event event)
{
    Max17335State *s = MAX17335(dev);
    if (event == I2C_START_SEND) {
        s->have_index = false; s->wphase = 0;
    } else if (event == I2C_START_RECV) {
        s->rphase = 0;
    }
    return 0;
}

static int mx_send(I2CSlave *dev, uint8_t data)
{
    Max17335State *s = MAX17335(dev);
    if (!s->have_index) {
        s->index = data; s->have_index = true; s->wphase = 0;
        return 0;
    }
    if (s->wphase == 0) {
        s->lo = data; s->wphase = 1;
    } else {
        s->regs[s->index] = s->lo | (data << 8);
        mx_log(s, "write reg 0x%02x = 0x%04x", s->index, s->regs[s->index]);
        s->wphase = 0;
    }
    return 0;
}

static uint8_t mx_recv(I2CSlave *dev)
{
    Max17335State *s = MAX17335(dev);
    uint16_t v = s->regs[s->index];
    uint8_t b = s->rphase == 0 ? (v & 0xff) : (v >> 8);
    if (s->rphase == 0) {
        mx_log(s, "read reg 0x%02x -> 0x%04x", s->index, v);
    }
    s->rphase ^= 1;
    return b;
}

static void mx_realize(DeviceState *dev, Error **errp)
{
    Max17335State *s = MAX17335(dev);
    int soc = env_int("OURS_BATT_SOC_PCT", 80, 1, 100);
    int mv = env_int("OURS_BATT_VOLT_MV", 3980, 3300, 4350);
    int dc = env_int("OURS_BATT_TEMP_DECIC", 250, -100, 500);
    memset(s->regs, 0, sizeof(s->regs));
    if (I2C_SLAVE(dev)->address == 0x0b) {           /* extended bank: plain storage only */
        mx_log(s, "extended-bank slave realized (plain storage, HARNESS ASSUMPTION H50)");
        return;
    }
    s->regs[0x21] = 0x0001;                           /* version */
    s->regs[0x06] = soc >= 100 ? 0x5f00 : (uint16_t)((2 * soc - 1) * 12160 / 99);   /* SOC 8.8: level = 1 + 99*raw/24320 */
    s->regs[0x1a] = (uint16_t)(mv * 64 / 5);          /* raw = mV * 64 / 5, i.e. mV = (raw*5+32)/64 */
    s->regs[0x1b] = (uint16_t)(int16_t)(dc * 256 / 10);   /* 1/256 C */
    s->regs[0x1c] = 0;                                /* no current */
    s->regs[0xdb] = (uint16_t)(mv * 16 / 5);          /* pack-side voltage, diagnostics only */
    s->regs[0x61] = 0x00f9;                           /* CommStat reset, init unlocks/relocks */
    mx_log(s, "realized: SOC %d%% (raw 0x%04x), %d mV (raw 0x%04x), temp %d decic (raw 0x%04x), no charge source (HARNESS ASSUMPTION H50)",
           soc, s->regs[0x06], mv, s->regs[0x1a], dc, s->regs[0x1b]);
}

static const VMStateDescription vmstate_mx = { .name = TYPE_MAX17335, .unmigratable = true };

static void mx_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    dc->desc = "MAX17335-family battery gauge (HARNESS ASSUMPTION H50 fixed-scenario register model)";
    dc->realize = mx_realize;
    dc->vmsd = s4_enabled() ? NULL : &vmstate_mx; /* S4: the test devices are saved by the s4 section */
    ic->event = mx_event;
    ic->send = mx_send;
    ic->recv = mx_recv;
}

static const TypeInfo mx_info = {
    .name = TYPE_MAX17335,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Max17335State),
    .class_init = mx_class_init,
};

static void mx_register_types(void) { type_register_static(&mx_info); }
type_init(mx_register_types)

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_max17335.inc"
