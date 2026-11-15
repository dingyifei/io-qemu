/* Physical button input connected to a board-selected GPIO.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qapi/error.h"
#include "qapi/util.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "sysemu/reset.h"
#include "qemu/timer.h"
#include "ui/input.h"
#include "miband_keyboard.h"
#include "ours_live.h"

#define TYPE_MIBAND_GPIO_BUTTON "miband-gpio-button"
OBJECT_DECLARE_SIMPLE_TYPE(GpioButtonState, MIBAND_GPIO_BUTTON)

struct GpioButtonState {
    DeviceState parent_obj;
    DeviceState *target;
    uint32_t pin;
    bool active_low, pressed;
    char *key_code;
    QKeyCode key;
    qemu_irq output;
    /* HARNESS ASSUMPTION (B2): optional scripted presses in virtual time, env OURS_CROWN_SCRIPT="<ms>:d|u,..." (off when unset). */
    struct { int64_t ns; bool down; } script[64];
    unsigned nscript, next;
    QEMUTimer *timer;
    /* live keyboard crown (OURS_LCDC_WINDOW), HARNESS ASSUMPTION: see ours_crown_live */
    QEMUTimer *live_timer;
    int64_t live_down_ns, live_hist[4];
    bool live_up_pending;
};

static void gpio_button_set(GpioButtonState *s, bool pressed)
{
    s->pressed = pressed;
    qemu_set_irq(s->output, pressed ^ s->active_low);
}

static void gpio_button_script_cb(void *opaque)
{
    GpioButtonState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    while (s->next < s->nscript && s->script[s->next].ns <= now) {
        bool down = s->script[s->next++].down;
        fprintf(stderr, "gpio-button: t=%" PRId64 "ms pin %u %s (scripted, HARNESS ASSUMPTION H48)\n",
                now / 1000000, s->pin, down ? "pressed" : "released");
        gpio_button_set(s, down);
    }
    if (s->next < s->nscript) {
        timer_mod(s->timer, s->script[s->next].ns);
    }
}

static GpioButtonState *crown_live;

bool ours_crown_present(void) { return crown_live != NULL; }

/* Input socket (HARNESS ASSUMPTION H73): called from the socket's round hook of the vCPU loop (or, with the tick carrier, from its
 * virtual-clock tick), BQL held; the same edge as a scripted press or release (gpio_button_script_cb), the log text differs only in "socket"
 * for "scripted". */
void ours_crown_inject(bool down)
{
    GpioButtonState *s = crown_live;

    if (!s) { return; }
    fprintf(stderr, "gpio-button: t=%" PRId64 "ms pin %u %s (socket, HARNESS ASSUMPTION H48)\n",
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000, s->pin, down ? "pressed" : "released");
    gpio_button_set(s, down);
}

static void crown_live_cb(void *opaque)
{
    GpioButtonState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->pressed) {
        fprintf(stderr, "gpio-button: t=%" PRId64 "ms pin %u released (live %s, HARNESS ASSUMPTION H48)\n", now / 1000000, s->pin,
                s->live_up_pending ? "key-up after the 150 ms stretch" : "auto-release at 2.5 s");
        gpio_button_set(s, false);
    }
    s->live_up_pending = false;
}

/* Keyboard crown. HARNESS ASSUMPTIONS: a press shorter than 150 ms virtual is stretched to 150 ms (a host tap is ~40 ms virtual
 * under -icount shift=3); a held press is auto-released after 2.5 s virtual (keeps the 3 s focus-mode hold out of reach);
 * a 5th press-down inside 15 s virtual is dropped (keeps the 5-press factory-reset prep out of reach). */
void ours_crown_live(bool down)
{
    GpioButtonState *s = crown_live;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    if (!s) { return; }
    if (down) {
        if (s->pressed) { return; }
        if (s->live_hist[0] && now - s->live_hist[0] < 15000000000LL) {
            fprintf(stderr, "gpio-button: t=%" PRId64 "ms live press DROPPED: 5th press inside 15 s (HARNESS ASSUMPTION H48 guard)\n", now / 1000000);
            return;
        }
        for (i = 0; i < 3; i++) { s->live_hist[i] = s->live_hist[i + 1]; }
        s->live_hist[3] = now;
        s->live_down_ns = now;
        s->live_up_pending = false;
        fprintf(stderr, "gpio-button: t=%" PRId64 "ms pin %u pressed (live, HARNESS ASSUMPTION H48)\n", now / 1000000, s->pin);
        gpio_button_set(s, true);
        timer_mod(s->live_timer, now + 2500000000LL);
    } else if (s->pressed) {
        int64_t at = s->live_down_ns + 150000000LL;
        s->live_up_pending = true;
        timer_mod(s->live_timer, at > now ? at : now);
    }
}

static void gpio_button_event(DeviceState *dev, bool down)
{
    GpioButtonState *s = MIBAND_GPIO_BUTTON(dev);
    gpio_button_set(s, down);
}

static void gpio_button_reset(DeviceState *dev)
{
    gpio_button_set(MIBAND_GPIO_BUTTON(dev), false);
}

static void gpio_button_system_reset(void *opaque)
{
    gpio_button_reset(DEVICE(opaque));
}

static void gpio_button_realize(DeviceState *dev, Error **errp)
{
    GpioButtonState *s = MIBAND_GPIO_BUTTON(dev);

    s->key = s->key_code ?
        qapi_enum_parse(&QKeyCode_lookup, s->key_code, Q_KEY_CODE__MAX, NULL) :
        Q_KEY_CODE__MAX;
    if (!s->target || s->pin >= 96 || s->key == Q_KEY_CODE__MAX) {
        error_setg(errp, "GPIO button requires target, pin 0..95 and a valid key-code");
        return;
    }
    if (!miband_keyboard_register(dev, s->key, gpio_button_event, errp)) {
        return;
    }
    qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in_named(s->target, "input", s->pin));
    /* A discrete GPIO endpoint has no parent bus to traverse on reset. */
    qemu_register_reset(gpio_button_system_reset, dev);
    gpio_button_reset(dev);
    if (s->pin == 1) {
        crown_live = s;
        s->live_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, crown_live_cb, s);
    }
    {
        const char *e = getenv("OURS_CROWN_SCRIPT");
        if (e && *e && s->pin == 1) {
            char *copy = g_strdup(e), *p, *tok, *save = NULL;
            for (p = copy; (tok = strtok_r(p, ",", &save)) && s->nscript < 64; p = NULL) {
                long ms; char ud;
                if (sscanf(tok, "%ld:%c", &ms, &ud) == 2 && (ud == 'd' || ud == 'u')) {
                    s->script[s->nscript].ns = (int64_t)ms * 1000000;
                    s->script[s->nscript].down = (ud == 'd');
                    s->nscript++;
                }
            }
            g_free(copy);
            fprintf(stderr, "gpio-button: OURS_CROWN_SCRIPT parsed: %u edges for pin %u\n", s->nscript, s->pin);
            s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gpio_button_script_cb, s);
            if (s->nscript) { timer_mod(s->timer, s->script[0].ns); }
        }
    }
}

static void gpio_button_unrealize(DeviceState *dev)
{
    qemu_unregister_reset(gpio_button_system_reset, dev);
    miband_keyboard_unregister(dev);
    gpio_button_reset(dev);
}

static void gpio_button_init(Object *obj)
{
    GpioButtonState *s = MIBAND_GPIO_BUTTON(obj);
    qdev_init_gpio_out(DEVICE(s), &s->output, 1);
}

static Property gpio_button_properties[] = {
    DEFINE_PROP_LINK("target", GpioButtonState, target, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_UINT32("pin", GpioButtonState, pin, 0),
    DEFINE_PROP_BOOL("active-low", GpioButtonState, active_low, true),
    DEFINE_PROP_STRING("key-code", GpioButtonState, key_code),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription vmstate_gpio_button = {
    .name = TYPE_MIBAND_GPIO_BUTTON,
    .unmigratable = true,
};

static void gpio_button_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->desc = "Board GPIO button with host keyboard input";
    dc->user_creatable = true;
    dc->hotpluggable = false;
    dc->realize = gpio_button_realize;
    dc->unrealize = gpio_button_unrealize;
    dc->reset = gpio_button_reset;
    dc->vmsd = s4_enabled() ? NULL : &vmstate_gpio_button; /* S4: the test devices are saved by the s4 section */
    device_class_set_props(dc, gpio_button_properties);
}

static const TypeInfo gpio_button_info = {
    .name = TYPE_MIBAND_GPIO_BUTTON,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(GpioButtonState),
    .instance_init = gpio_button_init,
    .class_init = gpio_button_class_init,
};

static void gpio_button_register_types(void)
{
    type_register_static(&gpio_button_info);
}
type_init(gpio_button_register_types)

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_gpio_button.inc"
