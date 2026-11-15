/* MAX77713 display VOM boost helper stand-in on an I2C bus (EMU-ONLY harness, off unless the machine creates it with OURS_PMIC77713=1).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * HARNESS ASSUMPTION H74: a stand-in for a display boost helper at 7-bit address 0x70 on logical I2C bus 1 (AP
 * controller i2c[1]); EN GPIO 0x2b, registers 0x0c and 0x10. The model ACKs address 0x70,
 * stores written bytes and returns them. It is a plain register file (ours_pmic77713_core.h): all registers reset 0 (UNK), no identity register, no behaviour, ACK independent of
 * the EN GPIO. Where a value comes from: the model holds no value of its own (it returns the bytes the guest wrote itself); nothing is imported from a
 * sheet.
 * Snapshot (S4/S5): the device is NOT in the snapshot tables, so a snapshot save or load with OURS_PMIC77713 set is refused (s4_snapshot.c, s4_fault_or_die).
 * Env OURS_REGDEV_LOG=1 prints the first 600 register accesses, in the same format as ots-regdev. */
#include "qemu/osdep.h"
#include "qemu/ours-envcache.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "ours_pmic77713_core.h"

#define TYPE_OURS_PMIC77713 "ours-pmic77713"
OBJECT_DECLARE_SIMPLE_TYPE(OursPmic77713State, OURS_PMIC77713)

struct OursPmic77713State {
    I2CSlave parent_obj;
    Pmic77713Core core;
    unsigned logn;
};

static void pmic_log(OursPmic77713State *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void pmic_log(OursPmic77713State *s, const char *fmt, ...)
{
    va_list ap;
    if (!OURS_ENV_IS_SET("OURS_REGDEV_LOG") || s->logn >= 600) { return; }
    s->logn++;
    fprintf(stderr, "regdev: t=%" PRId64 "ms max77713@0x%02x ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000, I2C_SLAVE(s)->address);
    va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}

static int pmic_event(I2CSlave *dev, enum i2c_event event)
{
    OursPmic77713State *s = OURS_PMIC77713(dev);
    if (event == I2C_START_SEND) {
        pmic77713_core_start_send(&s->core);
    }
    return 0;
}

static int pmic_send(I2CSlave *dev, uint8_t data)
{
    OursPmic77713State *s = OURS_PMIC77713(dev);
    int reg = pmic77713_core_send(&s->core, data);
    if (reg >= 0) {
        pmic_log(s, "write reg 0x%02x = 0x%02x", reg, data);
    }
    return 0;
}

static uint8_t pmic_recv(I2CSlave *dev)
{
    OursPmic77713State *s = OURS_PMIC77713(dev);
    uint8_t reg, v = pmic77713_core_recv(&s->core, &reg);
    pmic_log(s, "read reg 0x%02x -> 0x%02x", reg, v);
    return v;
}

static void pmic_realize(DeviceState *dev, Error **errp)
{
    OursPmic77713State *s = OURS_PMIC77713(dev);
    pmic77713_core_reset(&s->core);
    pmic_log(s, "realized (HARNESS ASSUMPTION H74): plain register file, no identity register, no behaviour");
}

static const VMStateDescription vmstate_pmic = { .name = TYPE_OURS_PMIC77713, .unmigratable = true };

static void pmic_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    dc->desc = "MAX77713 stand-in register file (HARNESS ASSUMPTION H74)";
    dc->realize = pmic_realize;
    dc->vmsd = &vmstate_pmic;
    ic->event = pmic_event;
    ic->send = pmic_send;
    ic->recv = pmic_recv;
}

static const TypeInfo pmic_info = {
    .name = TYPE_OURS_PMIC77713,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(OursPmic77713State),
    .class_init = pmic_class_init,
};

static void pmic_register_types(void) { type_register_static(&pmic_info); }
type_init(pmic_register_types)
