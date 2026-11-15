# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Synthetic OTA packages for the image-builder tests.

Every byte is generated here from a seed (random bytes plus the few structures
the builder reads).  No vendor byte, name or address appears.  Names and
numbers are invented for the test.
"""
import hashlib
import json
import os
import random
import struct
import zipfile

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "image")

# --- invented layout -------------------------------------------------------
NOR_UNIT, NAND_PAGE, NAND_BLOCK_PAGES = 512, 2048, 4
BLOCK = NAND_PAGE * NAND_BLOCK_PAGES
NOR_ROWS = [  # name, byte start, byte length
    ("bootb", 0x4000, 0x8000), ("boota", 0xc000, 0x8000), ("meta", 0x14000, 0x1000),
    ("main", 0x16000, 0x40000), ("logs", 0x56000, 0x4000), ("core", 0x5a000, 0x20000),
    ("audio", 0x7a000, 0x40000), ("tail", 0xf8000, 0x8000)]
NAND_ROWS = [  # name, first block, blocks
    ("fonts", 1, 4), ("resa", 5, 32), ("otan", 37, 8), ("resb", 45, 32), ("datan", 77, 24)]
NAND_TOTAL_BLOCKS = 128
FLASH_BASE = 0x08000000
MAIN_WINDOW_BASE = 0x40000000
SIDE_WINDOW_BASE, SIDE_WINDOW_SIZE = 0x48000000, 0x100000
STAMP = 0x0badcafe
SHIM_OFFSET = 0xc100            # inside row "boota"


def thumb_stub(buf, stub_off, reg, lit_off, literal):
    """ldr r<reg>,[pc,#n]; bx r<reg> at stub_off with the literal at lit_off."""
    imm = lit_off - (((stub_off + 4) & ~3))
    assert imm >= 0 and imm % 4 == 0 and imm // 4 < 256
    struct.pack_into("<2H", buf, stub_off, 0x4800 | (reg << 8) | (imm // 4), 0x4700 | (reg << 3))
    struct.pack_into("<I", buf, lit_off, literal)


def table_bytes(rows, unit):
    out = b""
    for name, start, length in rows:
        rec = name.encode().ljust(0x68, b"\x00") + struct.pack("<3I", start // unit, length // unit, 0)
        out += rec
    return out


def make_ap(rnd, size=0x30000, release=0, literal=None, stub_reg=0, stub_off=0x10, lit_off=0x64,
            nor_rows=NOR_ROWS, extra_nor_table=False, with_tables=True, with_stub=True):
    buf = bytearray(rnd.randbytes(size))
    # random filler must not accidentally look like a table: random bytes never carry a zero-padded name area
    buf[:4] = b"\xff\xff\xff\xff"
    if literal is None:
        main = [r for r in nor_rows if r[0] == "main"][0]
        literal = FLASH_BASE + main[1] + 0x14 + 1
    if with_stub:
        thumb_stub(buf, stub_off, stub_reg, lit_off, literal)
    else:
        buf[0x10:0x20] = bytes(range(0x80, 0x90))
    if with_tables:
        nor = table_bytes(nor_rows, NOR_UNIT)
        nand = table_bytes([(n, b * BLOCK, c * BLOCK) for n, b, c in NAND_ROWS], NAND_PAGE)
        buf[0x8000:0x8000 + len(nor)] = nor
        buf[0x8000 + len(nor) + 0x40:0x8000 + len(nor) + 0x40 + len(nand)] = nand
        if extra_nor_table:
            buf[0x20000:0x20000 + len(nor)] = nor
    return bytes(buf)


def make_release(seed, **ap_kwargs):
    """Return {name: bytes} for a synthetic release; `seed` makes the contents differ."""
    rnd = random.Random(seed)
    files = {}
    files["fw_main.bin"] = make_ap(rnd, **ap_kwargs)
    core = bytearray(rnd.randbytes(0x8000))
    core[:4] = b"\xff\xff\xff\xff"
    thumb_stub(core, 0x10, 3, 0x14, FLASH_BASE + 0x5a000 + 0x21)
    files["fw_core.bin"] = bytes(core)
    audio = bytearray(rnd.randbytes(0x6000 + 16 * (seed % 5)))
    audio[:4] = b"\xff\xff\xff\xff"
    files["fw_audio.bin"] = bytes(audio)
    boot = bytearray(rnd.randbytes(0x4800))
    boot[:4] = struct.pack("<I", STAMP)
    thumb_stub(boot, 0x10, 0, 0x68, 0x08004015)
    files["fw_boot.bin"] = bytes(boot)
    side = bytearray(rnd.randbytes(0x9000))
    side[:4] = b"\xff\xff\xff\xff"
    files["fw_side.bin"] = bytes(side)
    files["cfg.json"] = rnd.randbytes(1500 + seed % 50)
    files["plug.dll"] = rnd.randbytes(0x3000)
    files["res1.bin"] = rnd.randbytes(20000 + 100 * seed)
    files["res2.bin"] = rnd.randbytes(61000)
    files["res3.bin"] = rnd.randbytes(10)
    files["res4.bin"] = b""
    return files


def manifest_for(files, overrides=None):
    modes = {
        "fw_main.bin": (1, "0", ""), "fw_core.bin": (1, "0", ""), "fw_audio.bin": (1, "0", ""),
        "fw_boot.bin": (1, "0", ""), "fw_side.bin": (1, "0", ""),
        "cfg.json": (2, "0x%x,0x%x" % (MAIN_WINDOW_BASE + 0x6c000, SIDE_WINDOW_BASE + 0xa000), ""),
        "plug.dll": (2, "0x%x" % (SIDE_WINDOW_BASE + 0xc000), ""),
        "res1.bin": (3, "M", "res1.bin"), "res2.bin": (3, "M", "sub/res2.bin"),
        "res3.bin": (3, "M", "sub/deep/er/res3.bin"), "res4.bin": (3, "M", "empty.bin"),
    }
    out = []
    for name, data in files.items():
        mode, addr, path = modes[name]
        out.append({"Name": name, "Size": len(data), "Md5": hashlib.md5(data).hexdigest(),
                    "BurnMode": mode, "BurnAddr": addr, "BurnPath": path})
    if overrides:
        overrides(out)
    return out


def write_package(path, files, manifest=None, as_zip=False, manifest_name="OtaFileInfo.json"):
    manifest = manifest if manifest is not None else manifest_for(files)
    raw = (json.dumps(manifest, indent=2)).encode()
    if as_zip:
        with zipfile.ZipFile(path, "w") as z:
            z.writestr(manifest_name, raw)
            for n, d in files.items():
                z.writestr(n, d)
    else:
        os.makedirs(path)
        with open(os.path.join(path, manifest_name), "wb") as f:
            f.write(raw)
        for n, d in files.items():
            with open(os.path.join(path, n), "wb") as f:
                f.write(d)
    return path


def base_config(**kw):
    cfg = {
        "geometry": {"nand_block_pages": NAND_BLOCK_PAGES},
        "windows": {"nor": {"base": MAIN_WINDOW_BASE}, "side": {"base": SIDE_WINDOW_BASE, "size": SIDE_WINDOW_SIZE}},
        "slots": {"fw_audio.bin": {"partition": "audio"}, "fw_boot.bin": {"partition": "bootb"},
                  "fw_side.bin": {"window": "side", "offset": 0}},
        "boot": {"entry_file": "fw_main.bin", "shim_offset": SHIM_OFFSET, "flash_base": FLASH_BASE},
        "stamp": {"value": STAMP, "files": ["fw_core.bin", "fw_side.bin"]},
        "standalone": {"core.bin": "fw_core.bin"},
        "nand": {"resource_partition": "resa", "font_partition": "fonts"},
    }
    cfg.update(kw)
    return cfg
