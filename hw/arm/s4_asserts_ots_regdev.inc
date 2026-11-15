/* SPDX-License-Identifier: GPL-2.0-or-later */
/* S5: build-time layout guard for OtsRegdevState (generated; the tables in s4_tables.inc were made from this layout) */
_Static_assert(sizeof(struct OtsRegdevState) == 448, "S4/S5: struct OtsRegdevState changed size; regenerate hw/arm/s4_tables.inc with scripts/s4-tables/gen_all.sh");
_Static_assert(offsetof(struct OtsRegdevState, part) == 168, "S4/S5: OtsRegdevState.part moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, regs) == 176, "S4/S5: OtsRegdevState.regs moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, pointer) == 432, "S4/S5: OtsRegdevState.pointer moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, selected) == 433, "S4/S5: OtsRegdevState.selected moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, ro_reg) == 436, "S4/S5: OtsRegdevState.ro_reg moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, logn) == 440, "S4/S5: OtsRegdevState.logn moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OtsRegdevState, parent_obj) == 0, "S4/S5: OtsRegdevState.parent_obj moved; regenerate hw/arm/s4_tables.inc");
