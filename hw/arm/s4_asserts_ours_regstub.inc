/* SPDX-License-Identifier: GPL-2.0-or-later */
/* S5: build-time layout guard for OursRegstub (generated; the tables in s4_tables.inc were made from this layout) */
_Static_assert(sizeof(struct OursRegstub) == 1136, "S4/S5: struct OursRegstub changed size; regenerate hw/arm/s4_tables.inc with scripts/s4-tables/gen_all.sh");
_Static_assert(offsetof(struct OursRegstub, label) == 1088, "S4/S5: OursRegstub.label moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, base) == 1096, "S4/S5: OursRegstub.base moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, size) == 1104, "S4/S5: OursRegstub.size moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, store) == 1112, "S4/S5: OursRegstub.store moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, trace) == 1120, "S4/S5: OursRegstub.trace moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, logged) == 1124, "S4/S5: OursRegstub.logged moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, latch_logged) == 1128, "S4/S5: OursRegstub.latch_logged moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, parent_obj) == 0, "S4/S5: OursRegstub.parent_obj moved; regenerate hw/arm/s4_tables.inc");
_Static_assert(offsetof(struct OursRegstub, mr) == 816, "S4/S5: OursRegstub.mr moved; regenerate hw/arm/s4_tables.inc");
