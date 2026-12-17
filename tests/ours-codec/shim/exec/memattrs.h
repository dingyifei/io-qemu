/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SHIM_MEMATTRS_H
#define SHIM_MEMATTRS_H
typedef struct MemTxAttrs { unsigned unspecified; } MemTxAttrs;
#define MEMTXATTRS_UNSPECIFIED ((MemTxAttrs) { 1 })
typedef uint32_t MemTxResult;
#define MEMTX_OK 0u
#define MEMTX_ERROR 1u
#endif
