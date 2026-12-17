/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_MEMORY_H
#define SHIM_MEMORY_H
#include "exec/hwaddr.h"
#include "exec/memattrs.h"
typedef struct Object Object;
typedef struct MemoryRegion { uint8_t *ram; uint64_t size; } MemoryRegion;
enum device_endian { DEVICE_LITTLE_ENDIAN };
typedef struct MemoryRegionOps {
    MemTxResult (*read_with_attrs)(void *, hwaddr, uint64_t *, unsigned, MemTxAttrs);
    MemTxResult (*write_with_attrs)(void *, hwaddr, uint64_t, unsigned, MemTxAttrs);
    enum device_endian endianness;
    struct { unsigned min_access_size, max_access_size; bool unaligned; } valid, impl;
} MemoryRegionOps;
static inline void memory_region_init_io(MemoryRegion *m, Object *o, const MemoryRegionOps *ops, void *op, const char *n, uint64_t z)
{ (void)o; (void)ops; (void)op; (void)n; m->size = z; }
static inline bool memory_region_is_ram(MemoryRegion *m) { return m->ram != NULL; }
static inline uint64_t memory_region_size(MemoryRegion *m) { return m->size; }
static inline void *memory_region_get_ram_ptr(MemoryRegion *m) { return m->ram; }
#endif
