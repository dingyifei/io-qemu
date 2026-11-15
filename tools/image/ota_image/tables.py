# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Structural scan for the partition tables an application image carries.

No offset is typed here.  A table is a run of at least MIN_ROWS consecutive
fixed-size records (see fmt.py); the scan finds every such run in the image
and classifies it by its own structure:

  block table   rows that follow each other without a gap, every start and
                count a whole number of erase blocks (counted in pages);
  linear table  anything else whose rows are in ascending order and do not
                overlap (counted in the NOR unit).

The result is accepted only when exactly one run of each kind remains
(optionally narrowed by partition names the config refers to).  Zero or
several candidates are refused, never guessed.
"""
import re
import struct

from .errors import Refusal
from . import fmt

_NAME_RE = re.compile(rb"^[A-Za-z0-9_.\-]{1,%d}$" % (fmt.NAME_AREA - 1))


class Row:
    def __init__(self, name, start, count, file_offset):
        self.name, self.raw_start, self.raw_count, self.file_offset = name, start, count, file_offset

    def __repr__(self):
        return "Row(%s,%#x,%#x)" % (self.name, self.raw_start, self.raw_count)


class Run:
    def __init__(self, offset, rows):
        self.offset, self.rows = offset, rows


def _record(data, off):
    """Return Row if the record at `off` is a plausible table record, else None."""
    if off < 0 or off + fmt.REC_SIZE > len(data):
        return None
    area = data[off:off + fmt.NAME_AREA]
    nul = area.find(b"\x00")
    if nul <= 0:
        return None
    if area[nul:].strip(b"\x00"):
        return None                       # bytes after the name must all be zero
    if not _NAME_RE.match(area[:nul]):
        return None
    start, count, tail = struct.unpack_from("<3I", data, off + fmt.NAME_AREA)
    if tail != 0 or count == 0 or start + count > 0xffffffff:
        return None
    return Row(area[:nul].decode("ascii"), start, count, off)


def find_runs(data):
    """Every maximal run of >= MIN_ROWS consecutive records at 4-byte aligned offsets."""
    runs = []
    valid_cache = {}

    def rec(o):
        if o not in valid_cache:
            valid_cache[o] = _record(data, o)
        return valid_cache[o]

    # cheap pre-filter: a record ends in a zero tail word, so every record start is a
    # 4-byte aligned position REC_SIZE-4 bytes before a run of four zero bytes
    start_candidates = []
    pos = 0
    while True:
        i = data.find(b"\x00" * 4, pos)
        if i < 0:
            break
        pos = (i & ~3) + 4                  # only 4-byte aligned positions can start a record
        o = i - (fmt.REC_SIZE - 4)
        if o >= 0 and o % 4 == 0:
            start_candidates.append(o)
    # candidates are record starts whose tail word is zero; test each and chain them
    cand = sorted(set(start_candidates))
    taken = set()
    for o in cand:
        if o in taken or rec(o) is None:
            continue
        # only maximal runs: skip when the previous slot is also a record
        if rec(o - fmt.REC_SIZE) is not None:
            continue
        rows = []
        p = o
        while rec(p) is not None:
            rows.append(rec(p))
            taken.add(p)
            p += fmt.REC_SIZE
        if len(rows) >= fmt.MIN_ROWS:
            runs.append(Run(o, rows))
    return runs


def _as_bytes(rows, unit):
    return [(r.name, r.raw_start * unit, r.raw_count * unit) for r in rows]


def is_block_table(run, page, block_pages):
    rows = run.rows
    for a, b in zip(rows, rows[1:]):
        if a.raw_start + a.raw_count != b.raw_start:
            return False
    return all(r.raw_start % block_pages == 0 and r.raw_count % block_pages == 0 for r in rows)


def is_linear_table(run, unit):
    prev_end = 0
    names = set()
    for r in run.rows:
        s, c = r.raw_start * unit, r.raw_count * unit
        if s < prev_end or r.name in names:
            return False
        prev_end = s + c
        names.add(r.name)
    return True


def scan(data, geometry, referenced_names=(), what="image"):
    """Return (linear_run, block_run).  Refuses on none or several candidates."""
    unit, page, block_pages = geometry["nor_unit"], geometry["nand_page"], geometry["nand_block_pages"]
    runs = find_runs(data)
    blocks = [r for r in runs if is_block_table(r, page, block_pages)]
    linear = [r for r in runs if r not in blocks and is_linear_table(r, unit)]
    # names the config refers to narrow the linear candidates (a name outside every candidate is refused later)
    if referenced_names and len(linear) > 1:
        narrowed = [r for r in linear if set(referenced_names) <= {x.name for x in r.rows}]
        if narrowed:
            linear = narrowed
    desc = lambda rs: ", ".join("%#x (%d rows: %s)" % (r.offset, len(r.rows), " ".join(x.name for x in r.rows[:6])) for r in rs)
    if not linear:
        raise Refusal("E-TABLE-MISSING", "%s: no linear (NOR-style) partition table found by the structural scan (%d record runs in total)" % (what, len(runs)))
    if len(linear) > 1:
        raise Refusal("E-TABLE-AMBIGUOUS", "%s: %d linear partition-table candidates: %s" % (what, len(linear), desc(linear)))
    if not blocks:
        raise Refusal("E-TABLE-MISSING", "%s: no block-aligned (NAND-style) partition table found by the structural scan" % what)
    if len(blocks) > 1:
        raise Refusal("E-TABLE-AMBIGUOUS", "%s: %d block-aligned partition-table candidates: %s" % (what, len(blocks), desc(blocks)))
    return linear[0], blocks[0]


class NorTable:
    def __init__(self, run, unit):
        self.file_offset = run.offset
        self.unit = unit
        self.rows = [{"name": n, "offset": s, "size": c, "end": s + c, "table_offset": r.file_offset,
                      "raw_start": r.raw_start, "raw_count": r.raw_count}
                     for r, (n, s, c) in zip(run.rows, _as_bytes(run.rows, unit))]
        self.by_name = {r["name"]: r for r in self.rows}
        if len(self.by_name) != len(self.rows):
            raise Refusal("E-TABLE-AMBIGUOUS", "linear partition table repeats a partition name")
        self.chip_size = max(r["end"] for r in self.rows)
        if self.chip_size & (self.chip_size - 1):
            raise Refusal("E-TABLE-UNITS", "linear partition table ends at %#x, which is not a power of two: the unit %d does not fit this table" % (self.chip_size, unit))


class BlockTable:
    def __init__(self, run, page, block_pages):
        self.file_offset = run.offset
        self.page, self.block_pages = page, block_pages
        self.block_size = page * block_pages
        self.rows = []
        for r in run.rows:
            self.rows.append({"name": r.name, "first_block": r.raw_start // block_pages, "blocks": r.raw_count // block_pages,
                              "offset": r.raw_start * page, "size": r.raw_count * page, "table_offset": r.file_offset,
                              "raw_start": r.raw_start, "raw_count": r.raw_count})
        self.by_name = {r["name"]: r for r in self.rows}
        if len(self.by_name) != len(self.rows):
            raise Refusal("E-TABLE-AMBIGUOUS", "block partition table repeats a partition name")
        self.end_block = max(r["first_block"] + r["blocks"] for r in self.rows)

    def total_blocks(self, override=None):
        if override:
            if override < self.end_block:
                raise Refusal("E-CONFIG", "nand_blocks %d is smaller than the table end %d" % (override, self.end_block))
            return override
        n = 1
        while n < self.end_block:
            n <<= 1
        return n
