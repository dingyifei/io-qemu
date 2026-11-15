# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Fixed constants of the builder, each justified as a FORMAT fact.

A fixed value is allowed here only when it is a property of a file format or
of the instruction set, not a value that belongs to one firmware release.
Anything else (addresses, slot names, stamp words, window bases) is taken
from the package, or from the user's config file.

PACKAGE FORMAT (the OTA package is a folder or ZIP with a JSON manifest):
  MANIFEST_NAME    file name of the manifest inside the package.
  KEY_*            keys of one manifest entry.
  MODE_*           meaning of the entry's burn-mode number, as the package states it:
                   1 = slot chosen from the partition table (address field "0"),
                   2 = absolute address(es) in the address field,
                   3 = file in the NAND resource file system at the path field
                       (address field "M").
PARTITION TABLE RECORD (the application image carries tables of fixed-size records):
  REC_SIZE, NAME_AREA   record size and the zero-padded name area at its start.
  Three little-endian words follow the name area: start, count, tail.
  The tail word is zero in every record seen; the scan requires it to be zero.
INSTRUCTION SET (ARM Thumb-2 16-bit encodings):
  `ldr Rt, [pc, #imm8*4]` is 0x4800 | Rt << 8 | imm8 (Rt 0..7).
  `bx Rm` is 0x4700 | Rm << 3.   `nop` (mov r8, r8) is 0x46c0.
  The entry shim is built from these encodings only.
GEOMETRY DEFAULTS (generic flash geometry, overridable in the config file):
  NOR_UNIT_DEFAULT       512: the unit in which the NOR table counts
  NAND_PAGE_DEFAULT      2048: the unit in which the NAND table counts
  NAND_BLOCK_PAGES_DEFAULT 64: pages per erase block
  These are the common geometry of the flash parts the table counts in; the
  scan checks that the tables are consistent with them (block alignment,
  contiguity, a power-of-two chip size) and refuses otherwise.
"""

MANIFEST_NAME = "OtaFileInfo.json"
KEY_NAME, KEY_SIZE, KEY_MD5, KEY_MODE, KEY_ADDR, KEY_PATH = (
    "Name", "Size", "Md5", "BurnMode", "BurnAddr", "BurnPath")
MODE_TABLE, MODE_ABSOLUTE, MODE_FILESYSTEM = 1, 2, 3
ADDR_TABLE = "0"          # address field of a table-slot entry
ADDR_FILESYSTEM = "M"     # address field of a file-system entry

REC_SIZE = 0x74
NAME_AREA = 0x68
MIN_ROWS = 3              # shortest run of records the scan reports as a table

THUMB_LDR_LIT_MASK, THUMB_LDR_LIT = 0xf800, 0x4800
THUMB_BX_MASK, THUMB_BX = 0xff87, 0x4700
THUMB_NOP = 0x46c0
STUB_SCAN_WINDOW = 0x40   # bytes at the start of the image searched for the entry stub

NOR_UNIT_DEFAULT = 512
NAND_PAGE_DEFAULT = 2048
NAND_BLOCK_PAGES_DEFAULT = 64

MAIN_WINDOW = "nor"       # label of the main NOR chip in the config's "windows" and in reports
BLANK_WORD = 0xffffffff   # erased flash word: the stamp step only replaces this
