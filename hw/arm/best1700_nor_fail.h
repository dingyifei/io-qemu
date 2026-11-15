/* SPDX-License-Identifier: GPL-2.0-or-later */
/* H59 (OURS_NOR_FAIL, EMU-ONLY harness option, default off): the pure address and byte-set logic of the
 * NOR program fault injection of hw/arm/best1700_flash.c. libc only, no QEMU header, so that a host
 * test can compile this very file under ASan and UBSan.
 *
 * One vocabulary. "Backing offset" = a byte offset into the shared 16 MiB XIP storage (s->backing),
 * which is also the AP-view flash offset. A NOR die byte at die address d lives at
 *   die_count 1:           backing d                       (the whole byte)
 *   die_count 2, die 0:    backing 2d and 2d+1             (the LOW nibble of each: die 0 drives the low
 *                                                            nibble of each wire byte, best1700_nor.h)
 *   die_count 2, die 1:    backing 2d and 2d+1             (the HIGH nibble of each)
 * A "dual" transaction drives both dies with the same die address (controller address / 2), so every
 * touched backing byte is driven completely; a non-dual transaction on a two-die controller drives die 0
 * alone, and the controller address is then a DIE address, not a backing offset.
 * A page program wraps inside its physical die page: die destination = (da & ~255) | ((da + i) & 255)
 * (best1700_nor.c, "A page program never spills into the next page"). */
#ifndef BEST1700_NOR_FAIL_H
#define BEST1700_NOR_FAIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* largest page span in backing bytes: 256 die bytes x 2 dies */
#define NOR_FAIL_PAGE_MAX 512u
/* largest dual payload (AP-view bytes) the controller accepts: tx_len = (n + first_half + 1) / 2 <= 256 */
#define NOR_FAIL_DUAL_MAX 512u
#define NOR_FAIL_SINGLE_MAX 256u
/* the option addresses the AP flash through its low 24 bits */
#define NOR_FAIL_ADDR_MASK 0x00ffffffu

/* Number of backing bytes a page program of tx_needed payload bytes drives (one entry per payload byte, two
 * per payload byte for a non-dual program on a two-die controller). 0 = not a valid program shape. */
static inline unsigned nor_fail_touch_count(unsigned die_count, bool dual, unsigned tx_needed)
{
    if ((die_count != 1 && die_count != 2) || (dual && die_count != 2) || !tx_needed ||
        tx_needed > (dual ? NOR_FAIL_DUAL_MAX : NOR_FAIL_SINGLE_MAX)) {
        return 0;
    }
    return (die_count == 2 && !dual) ? 2 * tx_needed : tx_needed;
}

/* The j-th touched backing byte of a page program (j < nor_fail_touch_count): its backing offset and the
 * mask of bits the program drives in it (0xff, or 0x0f for the die-0 nibbles of a non-dual two-die
 * program). Returns false for an invalid shape or j out of range. Offsets are at most one page span, never
 * beyond the page of the address. */
static inline bool nor_fail_touch(unsigned die_count, bool dual, uint32_t address, unsigned tx_needed,
                                  unsigned j, uint64_t *off, uint8_t *mask)
{
    unsigned n = nor_fail_touch_count(die_count, dual, tx_needed);

    if (!n || j >= n) {
        return false;
    }
    if (die_count == 1) {
        *off = ((uint64_t)address & ~(uint64_t)255) | (((uint64_t)address + j) & 255);
        *mask = 0xff;
    } else if (dual) {
        /* AP-view offset: the die page is 256 die bytes = 512 AP bytes */
        *off = ((uint64_t)address & ~(uint64_t)511) | (((uint64_t)address + j) & 511);
        *mask = 0xff;
    } else {
        /* die address = controller address; byte j / 2 of the payload, nibble pair j % 2 */
        uint64_t d = ((uint64_t)address & ~(uint64_t)255) | (((uint64_t)address + j / 2) & 255);

        *off = 2 * d + (j & 1);
        *mask = 0x0f;
    }
    return true;
}

/* Does the program touch any backing byte of [lo, hi)? */
static inline bool nor_fail_overlap(unsigned die_count, bool dual, uint32_t address, unsigned tx_needed,
                                    uint64_t lo, uint64_t hi)
{
    uint64_t off;
    uint8_t mask;

    for (unsigned j = 0; nor_fail_touch(die_count, dual, address, tx_needed, j, &off, &mask); j++) {
        if (off >= lo && off < hi) {
            return true;
        }
    }
    return false;
}

/* The page span (backing offset, length) that one page program can change: what the ignore mode restores.
 * false for an invalid shape. */
static inline bool nor_fail_page(unsigned die_count, bool dual, uint32_t address,
                                 uint64_t *pg, uint64_t *len)
{
    if ((die_count != 1 && die_count != 2) || (dual && die_count != 2)) {
        return false;
    }
    if (die_count == 1) {
        *pg = (uint64_t)address & ~(uint64_t)255;
        *len = 256;
    } else if (dual) {
        *pg = (uint64_t)address & ~(uint64_t)511;
        *len = 512;
    } else {
        *pg = ((uint64_t)address & ~(uint64_t)255) * 2;
        *len = 512;
    }
    return true;
}

/* The backing span an erase of this opcode (0x20, 0x52, 0xd8) at the controller address covers.
 * false for another opcode or an invalid shape. */
static inline bool nor_fail_erase_span(unsigned die_count, bool dual, uint8_t opcode, uint32_t address,
                                       uint64_t *start, uint64_t *len)
{
    uint64_t es = opcode == 0x20 ? 4096 : opcode == 0x52 ? 32768 : opcode == 0xd8 ? 65536 : 0;
    uint64_t da = dual ? (uint64_t)address / 2 : address;

    if (!es || (die_count != 1 && die_count != 2) || (dual && die_count != 2)) {
        return false;
    }
    *start = (da & ~(es - 1)) * die_count;
    *len = es * die_count;
    return true;
}

/* Parse-time range: lo = low 24 bits of addr, hi = lo + len clamped to the backing size. false (and no
 * output) when lo is not inside the backing (nothing could ever match), so the caller refuses to start. */
static inline bool nor_fail_range(uint64_t addr, uint64_t len, uint64_t backing_size,
                                  uint64_t *lo, uint64_t *hi, bool *clamped)
{
    uint64_t l = addr & NOR_FAIL_ADDR_MASK, h;

    if (!backing_size || l >= backing_size) {
        return false;
    }
    h = l + len;                /* len <= 0x1000000 at the caller, no wrap */
    *clamped = h > backing_size || h < l;
    if (*clamped) {
        h = backing_size;
    }
    *lo = l;
    *hi = h;
    return true;
}

/* count field: the option text is 64 bit, the counter is 32 bit; saturate instead of truncating. */
static inline unsigned nor_fail_count_clamp(uint64_t c)
{
    return c > UINT32_MAX ? UINT32_MAX : (unsigned)c;
}

/* One matching program: take one injection if any is left. */
static inline bool nor_fail_take(unsigned *count, unsigned *injected)
{
    if (!*count) {
        return false;
    }
    (*count)--;
    (*injected)++;
    return true;
}

/* Corrupt mode: invert the driven bits of every touched backing byte that lies in [lo, hi) and inside the
 * backing. Bytes outside the backing are skipped and counted in *skipped. Returns the number inverted. */
static inline unsigned nor_fail_invert(uint8_t *backing, uint64_t backing_size, unsigned die_count, bool dual,
                                       uint32_t address, unsigned tx_needed, uint64_t lo, uint64_t hi,
                                       unsigned *skipped)
{
    unsigned done = 0;
    uint64_t off;
    uint8_t mask;

    for (unsigned j = 0; nor_fail_touch(die_count, dual, address, tx_needed, j, &off, &mask); j++) {
        if (off < lo || off >= hi) {
            continue;
        }
        if (!backing || off >= backing_size) {
            (*skipped)++;
            continue;
        }
        backing[off] ^= mask;
        done++;
    }
    return done;
}

/* Ignore mode: save and restore one page span. false (nothing copied) when the span does not fit the
 * buffer or the backing. */
static inline bool nor_fail_save(uint8_t *save, size_t save_size, const uint8_t *backing,
                                 uint64_t backing_size, uint64_t pg, uint64_t len)
{
    if (!backing || len > save_size || pg > backing_size || len > backing_size - pg) {
        return false;
    }
    memcpy(save, backing + pg, len);
    return true;
}

static inline bool nor_fail_restore(uint8_t *backing, uint64_t backing_size, const uint8_t *save,
                                    size_t save_size, uint64_t pg, uint64_t len)
{
    if (!backing || len > save_size || pg > backing_size || len > backing_size - pg) {
        return false;
    }
    memcpy(backing + pg, save, len);
    return true;
}

#endif
