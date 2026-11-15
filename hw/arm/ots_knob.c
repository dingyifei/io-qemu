/* Optical-encoder ("OTS") knob sensor model for the crown wheel, scripted in virtual time.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION model, not a device observation. Register map:
 * identity regs 0x1b (a1/b1/c1), 0x00=0x58, 0x01=0x5b, 0x19=0x04; motion flag reg 0x02 bit 7;
 * 12-bit signed X/Y deltas: high nibbles in reg 0x12 (X<<4 | Y), low bytes at 0x03 (X) and 0x04 (Y) read as a 2-byte burst from 0x03.
 * Labelled assumptions:
 *   A1 sensor sits on I2C port 0 (set by the -device bus=); A2 we answer 0xa1 on 0x1b; A3 writes to unknown registers are echoed;
 *   A4 the second burst byte is Y low via pointer increment; A5 IRQ is idle high, active low, one falling edge per queued sample;
 *   A6 the samples come from env OURS_KNOB_SCRIPT="<virtual ms>:<X>[:<Y>],..." (X,Y signed counts), off when unset;
 *   H57 register 0x06 bit 7 is a self-clearing reset request that reads 1 for OTS_RESET_NS of virtual time after the write (rules and
 *   what is NOT established: ots_knob_regs.h; no public chip sheet).
 * No guest code is modified. */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "ours_live.h"
#include "ots_knob_regs.h"

#define TYPE_OTS_KNOB "ots-knob"
OBJECT_DECLARE_SIMPLE_TYPE(OtsKnobState, OTS_KNOB)

#define OTS_MAXQ 16
#define OTS_MAXSCRIPT 128
#define OTS_LOGCAP 4000

typedef struct { int64_t ns; int x, y; } OtsStep;

struct OtsKnobState {
    I2CSlave parent_obj;
    DeviceState *target;
    uint32_t irq_pin;
    uint8_t regs[256];
    uint8_t pointer;
    bool selected, burst03;
    int qx[OTS_MAXQ], qy[OTS_MAXQ];
    unsigned qn;
    qemu_irq irq;
    OtsStep script[OTS_MAXSCRIPT];
    unsigned nscript, next;
    QEMUTimer *timer;
    unsigned logn;
    /* H57, appended after logn so no earlier field moves (the S4 snapshot byte-range table of this struct stays valid for the old part):
     * virtual time until which register 0x06 bit 7 reads 1; 0 = no reset requested yet. Plain data, no timer (ots_knob_regs.h). */
    int64_t rst_until_ns;
};

static void ots_log(OtsKnobState *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void ots_log(OtsKnobState *s, const char *fmt, ...)
{
    va_list ap;
    if (s->logn >= OTS_LOGCAP) { return; }
    s->logn++;
    fprintf(stderr, "ots-knob: t=%" PRId64 "ms ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000);
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}

static void ots_irq_update(OtsKnobState *s, bool pulse)
{
    if (pulse) { qemu_set_irq(s->irq, 1); }              /* new falling edge for the next sample */
    qemu_set_irq(s->irq, s->qn ? 0 : 1);
}

static void ots_pop(OtsKnobState *s)
{
    if (!s->qn) { return; }
    memmove(s->qx, s->qx + 1, (s->qn - 1) * sizeof(int));
    memmove(s->qy, s->qy + 1, (s->qn - 1) * sizeof(int));
    s->qn--;
    s->burst03 = false;
    ots_irq_update(s, true);
}

static int ots_event(I2CSlave *dev, enum i2c_event event)
{
    OtsKnobState *s = OTS_KNOB(dev);
    if (event == I2C_START_SEND) {
        s->selected = false;
        s->burst03 = false;
    } else if (event == I2C_FINISH) {
        bool b = s->burst03;
        s->burst03 = false;                               /* never let a stale flag pop a later sample */
        if (b && s->qn) {
            ots_log(s, "burst from 0x03 ended without reading 0x04: sample popped");
            ots_pop(s);
        }
    }
    return 0;
}

static int ots_send(I2CSlave *dev, uint8_t data)
{
    OtsKnobState *s = OTS_KNOB(dev);
    uint8_t reg;
    if (!s->selected) {
        s->pointer = data;
        s->selected = true;
        return 0;
    }
    reg = s->pointer++;
    switch (reg) {
    case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x12: case 0x19: case 0x1b:
        ots_log(s, "write to read-only reg 0x%02x = 0x%02x ignored", reg, data);
        return 0;
    case OTS_REG_CONFIG1:                                 /* H57: bit 7 is a self-clearing reset request; the rest is echo (A3) */
        s->regs[reg] = ots_cfg1_write(data, (data & OTS_CFG1_RESET) ? qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) : 0, &s->rst_until_ns);
        ots_log(s, "write reg 0x%02x = 0x%02x", reg, data);
        return 0;
    default:
        s->regs[reg] = data;                              /* A3: echo */
        ots_log(s, "write reg 0x%02x = 0x%02x", reg, data);
        return 0;
    }
}

static uint8_t ots_recv(I2CSlave *dev)
{
    OtsKnobState *s = OTS_KNOB(dev);
    uint8_t reg = s->pointer++;
    int x = s->qn ? s->qx[0] : 0, y = s->qn ? s->qy[0] : 0;
    uint8_t v;
    switch (reg) {
    case 0x00: v = 0x58; break;
    case 0x01: v = 0x5b; break;
    case 0x02: v = s->qn ? 0x80 : 0x00; break;
    case 0x03: v = x & 0xff; s->burst03 = s->qn > 0; break;
    case 0x04: v = y & 0xff; break;
    case 0x12: v = (((x >> 8) & 0xf) << 4) | ((y >> 8) & 0xf); break;
    case 0x19: v = 0x04; break;
    case 0x1b: v = 0xb1; break;                           /* H16: identity 0xB1 (was 0xa1, assumption A2) */
    case OTS_REG_CONFIG1:                                 /* H57: pure function of the stored byte and the virtual clock, no state change */
        v = ots_cfg1_read(s->regs[reg], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->rst_until_ns); break;
    default:   v = s->regs[reg]; break;
    }
    if (reg != 0x02 || s->qn) {
        ots_log(s, "read reg 0x%02x -> 0x%02x (queue %u)", reg, v, s->qn);
    }
    if (reg == 0x04 && s->burst03) {
        s->burst03 = false;
        ots_pop(s);                                       /* A4: burst of 0x03,0x04 completes the sample */
    }
    return v;
}

/* One sample into the queue, as the script timer does it; src is "script" or (input socket) "socket", the only difference in the log text.
 * Returns true when the sample was queued, false when the queue (OTS_MAXQ) was full and the sample was dropped (P-QB-05: the input socket logs it
 * as dropped; the model's own state and log text are the same as before, the script timer ignores the result). */
static bool ots_queue_sample(OtsKnobState *s, int x, int y, const char *src)
{
    if (s->qn < OTS_MAXQ) {
        s->qx[s->qn] = x; s->qy[s->qn] = y; s->qn++;
        ots_log(s, "%s sample X=%d Y=%d queued (queue %u): IRQ falls", src, x, y, s->qn);
        ots_irq_update(s, s->qn > 1);
        return true;
    }
    ots_log(s, "%s sample dropped: queue full", src);
    return false;
}

static void ots_timer_cb(void *opaque)
{
    OtsKnobState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    while (s->next < s->nscript && s->script[s->next].ns <= now) {
        OtsStep *st = &s->script[s->next++];
        ots_queue_sample(s, st->x, st->y, "script");
    }
    if (s->next < s->nscript) {
        timer_mod(s->timer, s->script[s->next].ns);
    }
}

static void ots_parse_script(OtsKnobState *s)
{
    const char *e = getenv("OURS_KNOB_SCRIPT");
    char *copy, *p, *tok, *save = NULL;
    if (!e || !*e) { return; }
    copy = g_strdup(e);
    for (p = copy; (tok = strtok_r(p, ",", &save)) && s->nscript < OTS_MAXSCRIPT; p = NULL) {
        long ms = 0, x = 0, y = 0;
        if (sscanf(tok, "%ld:%ld:%ld", &ms, &x, &y) >= 2) {
            s->script[s->nscript].ns = (int64_t)ms * 1000000;
            s->script[s->nscript].x = (int)x;
            s->script[s->nscript].y = (int)y;
            s->nscript++;
        }
    }
    g_free(copy);
    ots_log(s, "OURS_KNOB_SCRIPT parsed: %u samples (HARNESS ASSUMPTION A6)", s->nscript);
}

static OtsKnobState *ots_live_dev;

bool ours_knob_present(void) { return ots_live_dev != NULL; }

/* Input socket (HARNESS ASSUMPTION H73): called from the socket's round hook of the vCPU loop (or, with the tick carrier, from its
 * virtual-clock tick), BQL held; the same queue push as a scripted sample. Returns false only when the sample was dropped because the sensor's
 * queue was full; with no knob device there is nothing to drop and it returns true. */
bool ours_knob_inject(int x, int y)
{
    return ots_live_dev ? ots_queue_sample(ots_live_dev, x, y, "socket") : true;
}

/* Live keyboard step (HARNESS ASSUMPTION): two samples of dir * OURS_KNOB_STEP counts (default 400), now and +50 ms virtual,
 * appended to the same script the timer already drains, so the sensor model sees the same shape as a scripted gesture. */
void ours_knob_live_step(int dir)
{
    OtsKnobState *s = ots_live_dev;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const char *e = getenv("OURS_KNOB_STEP");
    int step = (e && atoi(e) > 0) ? atoi(e) : 400;
    int i;

    if (!s) { return; }
    if (s->next >= s->nscript) { s->next = s->nscript = 0; }
    if (s->nscript + 2 > OTS_MAXSCRIPT) { ots_log(s, "live step dropped: script full"); return; }
    if (s->nscript && s->script[s->nscript - 1].ns > now) { now = s->script[s->nscript - 1].ns; }
    for (i = 0; i < 2; i++) {
        s->script[s->nscript].ns = now + (int64_t)i * 50000000;
        s->script[s->nscript].x = dir * step;
        s->script[s->nscript].y = 0;
        s->nscript++;
    }
    ots_log(s, "live step dir %d x2 of %d counts (keyboard, HARNESS ASSUMPTION H51)", dir, step);
    timer_mod(s->timer, s->script[s->next].ns);
}

static void ots_realize(DeviceState *dev, Error **errp)
{
    OtsKnobState *s = OTS_KNOB(dev);
    ots_live_dev = s;
    qdev_init_gpio_out(dev, &s->irq, 1);
    if (s->target) {
        qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in_named(s->target, "input", s->irq_pin));
    }
    qemu_set_irq(s->irq, 1);                              /* A5: idle high */
    ots_parse_script(s);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ots_timer_cb, s);
    if (s->nscript) { timer_mod(s->timer, s->script[0].ns); }
    ots_log(s, "realized at address 0x%02x, irq pin %u", I2C_SLAVE(dev)->address, s->irq_pin);
}

static Property ots_props[] = {
    DEFINE_PROP_LINK("target", OtsKnobState, target, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_UINT32("irq-pin", OtsKnobState, irq_pin, 78),
    DEFINE_PROP_END_OF_LIST(),
};

/* Still an unmigratable stub as before. The H57 field is listed for a future migratable version; today the device is unmigratable and
 * S4 (vmsd = NULL) saves it through s4_tables.inc, which must be regenerated with scripts/s4-tables/gen_all.sh after this struct change
 * (new size 2664, rst_until_ns not yet in the ranges). The older state (registers, queue, script) was never listed. */
static const VMStateDescription vmstate_ots = {
    .name = TYPE_OTS_KNOB,
    .version_id = 1,
    .minimum_version_id = 1,
    .unmigratable = true,
    .fields = (VMStateField[]) {
        VMSTATE_INT64(rst_until_ns, OtsKnobState),
        VMSTATE_END_OF_LIST()
    },
};

static void ots_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    dc->desc = "Optical encoder knob sensor (HARNESS ASSUMPTION A1..A6, H21, H57 register model, scripted)";
    dc->realize = ots_realize;
    dc->vmsd = s4_enabled() ? NULL : &vmstate_ots; /* S4: the test devices are saved by the s4 section */
    device_class_set_props(dc, ots_props);
    ic->event = ots_event;
    ic->send = ots_send;
    ic->recv = ots_recv;
}

static const TypeInfo ots_info = {
    .name = TYPE_OTS_KNOB,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(OtsKnobState),
    .class_init = ots_class_init,
};

static void ots_register_types(void) { type_register_static(&ots_info); }
type_init(ots_register_types)

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_ots_knob.inc"
