/* SPDX-License-Identifier: GPL-2.0-or-later */
/* S5: build-time layout guard for MiBandDisplayBridge (generated; the tables in s4_tables.inc were made from this layout) */
_Static_assert(sizeof(struct MiBandDisplayBridge) == 24, "S4/S5: struct MiBandDisplayBridge changed size; regenerate hw/arm/s4_tables.inc with scripts/s4-tables/gen_all.sh");
_Static_assert(offsetof(struct MiBandDisplayBridge, console) == 0, "S4/S5: MiBandDisplayBridge.console moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct MiBandDisplayBridge, width) == 8, "S4/S5: MiBandDisplayBridge.width moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct MiBandDisplayBridge, height) == 12, "S4/S5: MiBandDisplayBridge.height moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct MiBandDisplayBridge, valid) == 16, "S4/S5: MiBandDisplayBridge.valid moved; regenerate hw/arm/s4_tables.inc");
