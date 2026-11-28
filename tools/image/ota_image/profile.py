# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""The firmware profile the builder writes (see docs/fwprofile.md).

Two parts:
  * derived keys: values that follow from the structure of the package (the partition
    table, the entry stub, sizes).  The builder writes them into fw-profile.json.
  * user keys: values only the user can supply.  The builder writes a template in which
    every value reads FILL-IN; the emulator reports a key that still reads FILL-IN.

Nothing here is a firmware value: the key names and the reasons are our own text.
"""
import json
import re

from .config import _check_profile, PROFILE_MAX_KEYS as MAX_KEYS, PROFILE_KEY_MAX as KEY_MAX, PROFILE_STR_MAX as NOTE_MAX

PLACEHOLDER = "FILL-IN"          # the emulator's marker (hw/arm/ours_fwprofile_core.h FWP_PLACEHOLDER)

# key, note (at most NOTE_MAX characters), why the builder cannot know it (README text, not written to the file)
USER_KEYS = [
    ("nor.tail_size", "bytes of erased flash a guest copy reads after the flash end; see the bus fault in the log",
     "how far a guest copy runs past the end of the flash is a property of the guest's own code, seen as a bus fault; the package does not state it"),
    ("bth.gpio_status_base", "three addresses; only with OURS_IMU_SAMPLES and a BTH image of its own",
     "the BTH image keeps them in a table inside its code; the builder does not decode code images"),
    ("bth.gpio_gate0", "one address; same use as bth.gpio_status_base",
     "same reason as bth.gpio_status_base"),
    ("btc.regstub", "pairs: base, size, ...; flat read-back register files for the BTC core",
     "which register blocks the controller firmware touches is learned by running it"),
    ("btc.selfclear", "pairs: word address, bit, ...; a command bit that reads clear after a write",
     "same reason as btc.regstub"),
    ("dma2.base", "one address; only with OURS_DMA2=1: base of the third AP DMA instance",
     "which DMA instance a guest uses, and where, is in the guest's own driver tables; the builder does not decode code images"),
    ("dma2.irq", "one integer; only with OURS_DMA2=1: the AP interrupt line of that instance",
     "same reason as dma2.base"),
    ("boot_remap.start", "flash offset; only with OURS_BOOT_REMAP=1: first byte of the preset remap window",
     "whether a boot ROM or loader turns a remap on before the guest runs, and which, is not in the package"),
    ("boot_remap.end", "flash offset; same use: last byte of that window (inclusive)",
     "same reason as boot_remap.start"),
    ("boot_remap.target", "flash offset; same use: where that window reads from",
     "same reason as boot_remap.start"),
    ("boot_remap.if_offset", "flash offset, optional with boot_remap.if_value: the preset's condition word",
     "the condition such a loader checks, if any, is not in the package"),
    ("boot_remap.if_value", "32-bit word, optional with boot_remap.if_offset: the value that word must hold",
     "same reason as boot_remap.if_offset"),
    ("chip_reset.inject_clear", "32-bit mask; with OURS_CHIP_RESET_INJECT: bits cleared after an entry ORs its bits in",
     "which bits of the boot-mode word a guest's own code clears when it sets a mode is a property of the guest; the package does not say"),
]


def sanitize(name):
    """A table row name as a profile key part: lower case, only a-z 0-9 . _ -."""
    return re.sub(r"[^a-z0-9._-]", "-", name.lower())


def derive(nor, nand, nand_report, shim_info, kernel_offset, shim_offset, nor_image_size):
    """Keys that follow from the package structure.  Returns (profile dict, notes list)."""
    prof = {"nor.chip_size": nor.chip_size, "nor.unit": nor.unit, "nor.image_size": nor_image_size}
    notes = []
    if shim_info:
        prof["nor.kernel_offset"] = kernel_offset
        prof["boot.entry"] = "0x%08x" % shim_info["literal"]
        if shim_offset is not None:
            prof["nor.shim_offset"] = shim_offset
    if nand_report is not None:
        prof["nand.page_size"] = nand.page
        prof["nand.block_size"] = nand.block_size
        prof["nand.total_blocks"] = nand_report["total_blocks"]
    rows = {}
    for r in nor.rows:
        key = "nor.part." + sanitize(r["name"])
        if len(key) > KEY_MAX:
            notes.append("row %s: key longer than %d characters, left out" % (r["name"], KEY_MAX))
        elif key in rows or key in prof:
            notes.append("row %s: key %s already used by another row, left out" % (r["name"], key))
        else:
            rows[key] = [r["offset"], r["size"]]
    room = MAX_KEYS - len(prof)
    if len(rows) > room:
        notes.append("%d table rows do not fit the profile's %d-key limit; only the first %d are written" % (len(rows), MAX_KEYS, room))
        rows = dict(list(rows.items())[:room])
    prof.update(rows)
    return prof, notes


def merge(derived, user):
    """Config keys win over derived keys; the result is checked against the emulator's rules."""
    out = dict(derived)
    out.update(user)
    if len(out) > MAX_KEYS:
        # drop derived partition keys first: they are the only optional bulk
        for k in [k for k in sorted(out) if k.startswith("nor.part.") and k not in user]:
            if len(out) <= MAX_KEYS:
                break
            del out[k]
    return _check_profile(out)


def template(supplied):
    """Template text for the user keys that the config did not supply."""
    t = {"_template": "NOT A PROFILE YET: replace each FILL-IN, then copy the lines you need into fw-profile.json"}
    for key, note, _why in USER_KEYS:
        if key in supplied:
            continue
        assert len(note) <= NOTE_MAX, key
        t["_note." + key] = note
        t[key] = PLACEHOLDER
    _check_profile(t)
    return (json.dumps(t, indent=2, sort_keys=True) + "\n").encode()
