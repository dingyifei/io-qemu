/* SPDX-License-Identifier: GPL-2.0-or-later */
/* S5: build-time layout guard for GpioButtonState (generated; the tables in s4_tables.inc were made from this layout) */
_Static_assert(sizeof(struct GpioButtonState) == 1296, "S4/S5: struct GpioButtonState changed size; regenerate hw/arm/s4_tables.inc with scripts/s4-tables/gen_all.sh");
_Static_assert(offsetof(struct GpioButtonState, target) == 160, "S4/S5: GpioButtonState.target moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, pin) == 168, "S4/S5: GpioButtonState.pin moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, active_low) == 172, "S4/S5: GpioButtonState.active_low moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, pressed) == 173, "S4/S5: GpioButtonState.pressed moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, key_code) == 176, "S4/S5: GpioButtonState.key_code moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, key) == 184, "S4/S5: GpioButtonState.key moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, output) == 192, "S4/S5: GpioButtonState.output moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, script) == 200, "S4/S5: GpioButtonState.script moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, nscript) == 1224, "S4/S5: GpioButtonState.nscript moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, next) == 1228, "S4/S5: GpioButtonState.next moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, timer) == 1232, "S4/S5: GpioButtonState.timer moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, live_timer) == 1240, "S4/S5: GpioButtonState.live_timer moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, live_down_ns) == 1248, "S4/S5: GpioButtonState.live_down_ns moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, live_hist) == 1256, "S4/S5: GpioButtonState.live_hist moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, live_up_pending) == 1288, "S4/S5: GpioButtonState.live_up_pending moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct GpioButtonState, parent_obj) == 0, "S4/S5: GpioButtonState.parent_obj moved; regenerate hw/arm/s4_tables.inc");
