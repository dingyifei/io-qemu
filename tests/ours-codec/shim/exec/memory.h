/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stand-in (test only): one address space, served by the test's shim_bus(). */
#ifndef SHIM_MEMORY_H
#define SHIM_MEMORY_H
#include "exec/hwaddr.h"
#include "exec/memattrs.h"
typedef struct Object Object;
typedef struct AddressSpace { int unused; } AddressSpace;
typedef struct MemoryRegion { uint64_t size; } MemoryRegion;
enum device_endian { DEVICE_LITTLE_ENDIAN };
typedef struct MemoryRegionOps {
    uint64_t (*read)(void *, hwaddr, unsigned);
    void (*write)(void *, hwaddr, uint64_t, unsigned);
    MemTxResult (*read_with_attrs)(void *, hwaddr, uint64_t *, unsigned, MemTxAttrs);
    MemTxResult (*write_with_attrs)(void *, hwaddr, uint64_t, unsigned, MemTxAttrs);
    enum device_endian endianness;
    struct { unsigned min_access_size, max_access_size; bool unaligned; } valid, impl;
} MemoryRegionOps;
static inline void memory_region_init_io(MemoryRegion *m, Object *o, const MemoryRegionOps *ops, void *op, const char *n, uint64_t z)
{ (void)o; (void)ops; (void)op; (void)n; m->size = z; }
MemTxResult shim_bus(hwaddr a, uint8_t *p, unsigned n, bool write);
static inline MemTxResult address_space_read(AddressSpace *s, hwaddr a, MemTxAttrs t, void *p, unsigned n) { (void)s; (void)t; return shim_bus(a, p, n, false); }
static inline MemTxResult address_space_write(AddressSpace *s, hwaddr a, MemTxAttrs t, void *p, unsigned n) { (void)s; (void)t; return shim_bus(a, p, n, true); }
#endif
