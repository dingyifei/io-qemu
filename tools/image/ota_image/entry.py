# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Entry shim: decode the entry stub of an image, generate the stand-in boot stub.

Facts used (see fmt.py): ARM Thumb 16-bit encodings only.  The image starts
with a small stub: `ldr Rt, [pc, #imm]` followed by `bx Rt`.  The word the
`ldr` loads (the literal) is the entry address.  The release-specific part,
the position of the stub and of its literal, is not typed: it is found by a
scan of the first bytes of the image, and the literal's file offset comes
from the decoded `ldr`.  The scan must find exactly one such pair.
"""
import struct

from .errors import Refusal
from . import fmt


def decode_stub(data, name="image", window=fmt.STUB_SCAN_WINDOW):
    """Return {stub_offset, register, literal_offset, literal} of the one `ldr Rt,[pc,#n]; bx Rt` pair."""
    hits = []
    top = min(len(data), window)
    for off in range(0, top - 3, 2):
        hw0, hw1 = struct.unpack_from("<2H", data, off)
        if (hw0 & fmt.THUMB_LDR_LIT_MASK) != fmt.THUMB_LDR_LIT:
            continue
        rt = (hw0 >> 8) & 7
        if (hw1 & fmt.THUMB_BX_MASK) != fmt.THUMB_BX or ((hw1 >> 3) & 0xf) != rt:
            continue
        lit_off = ((off + 4) & ~3) + (hw0 & 0xff) * 4
        if lit_off + 4 > len(data):
            continue
        hits.append({"stub_offset": off, "register": rt, "literal_offset": lit_off,
                     "literal": struct.unpack_from("<I", data, lit_off)[0]})
    if not hits:
        raise Refusal("E-ENTRY-NOSTUB", "%s: no `ldr Rt,[pc,#n]; bx Rt` pair in the first %#x bytes, so no entry can be read" % (name, window))
    if len(hits) > 1:
        raise Refusal("E-ENTRY-AMBIG", "%s: %d `ldr; bx` pairs in the first %#x bytes (at %s); the entry is ambiguous"
                      % (name, len(hits), window, ", ".join("%#x" % h["stub_offset"] for h in hits)))
    h = hits[0]
    if not h["literal"] & 1:
        raise Refusal("E-ENTRY-ARM", "%s: entry literal %#x at %#x has the Thumb bit clear" % (name, h["literal"], h["literal_offset"]))
    return h


def make_shim(register, literal):
    """12 bytes: `ldr Rt,[pc,#4]; bx Rt; nop; nop; .word literal`."""
    return struct.pack("<4HI", fmt.THUMB_LDR_LIT | (register << 8) | 1, fmt.THUMB_BX | (register << 3),
                       fmt.THUMB_NOP, fmt.THUMB_NOP, literal)
