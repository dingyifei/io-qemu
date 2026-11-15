# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""The user-filled config file: every value the package cannot tell the builder.

The file is JSON.  Numbers may be written as integers or as strings
("0x1000").  Unknown keys are refused so that a typo cannot silently turn
a step off.  See README.md for the meaning of each key; nothing in this
module contains a firmware value.
"""
import json
import os
import re

from .errors import Refusal
from . import fmt

_RESERVED_OUT = {"nor.bin", "nor-low.bin", "nor-full.bin", "tee-shim.bin", "image-profile.json", "fw-profile.json",
                 "fw-profile.template.json", "machine-properties.txt", "build-report.json", "nand"}


def num(value, what):
    if isinstance(value, bool):
        raise Refusal("E-CONFIG", "%s: expected a number, got a boolean" % what)
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        try:
            return int(value, 0)
        except ValueError:
            pass
    raise Refusal("E-CONFIG", "%s: %r is not a number" % (what, value))


def _only(d, allowed, what):
    if not isinstance(d, dict):
        raise Refusal("E-CONFIG", "%s must be an object" % what)
    bad = sorted(set(d) - set(allowed))
    if bad:
        raise Refusal("E-CONFIG", "%s: unknown key(s) %s" % (what, ", ".join(bad)))


# The emulator's profile reader (hw/arm/ours_fwprofile_core.h) is the rule; the limits below are its limits.
PROFILE_MAX_KEYS = 64            # FWP_MAX_KEYS
PROFILE_KEY_MAX = 47             # the key buffer is 48 bytes with the terminator
PROFILE_STR_MAX = 95             # the string buffer is 96 bytes with the terminator
PROFILE_VALS_MAX = 16            # FWP_MAX_VALS
_PROFILE_KEY = re.compile(r"^[a-z0-9._-]+$")
_PROFILE_STR = re.compile(r"^[ -~]*$")
_PROFILE_NUM = re.compile(r"^(?:0[xX][0-9a-fA-F]+|[0-9]+)$")     # a string the C reader stores as a number (fwp_num)


def _profile_number(text):
    """The value of a string the emulator's reader takes as a number (decimal or 0x hex, below 2**64), else None."""
    if not _PROFILE_NUM.match(text):
        return None
    v = int(text, 16) if text[:2] in ("0x", "0X") else int(text, 10)
    return v if v < 1 << 64 else None


def _check_profile(d):
    """Validate a firmware-profile object against the rules of the emulator's profile reader (docs/fwprofile.md)."""
    if not isinstance(d, dict):
        raise Refusal("E-CONFIG", "fw_profile must be an object")
    if len(d) > PROFILE_MAX_KEYS:
        raise Refusal("E-CONFIG", "fw_profile has more than %d keys" % PROFILE_MAX_KEYS)

    def scalar(k, v, in_array):
        if isinstance(v, bool) or isinstance(v, float):
            raise Refusal("E-CONFIG", "fw_profile.%s: only non-negative integers and strings are allowed" % k)
        if isinstance(v, int):
            if v < 0:
                raise Refusal("E-CONFIG", "fw_profile.%s: only non-negative integers and strings are allowed" % k)
            if v >= 1 << 64:
                raise Refusal("E-CONFIG", "fw_profile.%s: the integer does not fit 64 bits" % k)
        elif isinstance(v, str):
            if len(v) > PROFILE_STR_MAX:
                raise Refusal("E-CONFIG", "fw_profile.%s: string longer than %d characters" % (k, PROFILE_STR_MAX))
            if not _PROFILE_STR.match(v) or "\\" in v or '"' in v:
                raise Refusal("E-CONFIG", "fw_profile.%s: string has characters the profile reader rejects" % k)
            if in_array and _profile_number(v) is None:
                raise Refusal("E-CONFIG", "fw_profile.%s: an array element must be a number (an integer or a 0x string below 2**64)" % k)
        else:
            raise Refusal("E-CONFIG", "fw_profile.%s: unsupported value" % k)

    for k, v in d.items():
        if not _PROFILE_KEY.match(k):
            raise Refusal("E-CONFIG", "fw_profile key %r: only a-z, 0-9, '.', '_' and '-' are allowed" % k)
        if len(k) > PROFILE_KEY_MAX:
            raise Refusal("E-CONFIG", "fw_profile key %r: longer than %d characters" % (k, PROFILE_KEY_MAX))
        if isinstance(v, list):
            if len(v) > PROFILE_VALS_MAX:
                raise Refusal("E-CONFIG", "fw_profile.%s: more than %d elements" % (k, PROFILE_VALS_MAX))
            for x in v:
                scalar(k, x, True)
        else:
            scalar(k, v, False)
    if len(json.dumps(d)) > 65536:
        raise Refusal("E-CONFIG", "fw_profile is larger than 64 KiB")
    return d


class Config:
    def __init__(self, raw=None):
        raw = raw or {}
        _only(raw, ("config_version", "geometry", "tables", "auto_slots", "slots", "windows", "boot",
                    "stamp", "standalone", "factory", "nand", "fw_profile", "cores"), "config")
        g = raw.get("geometry", {})
        _only(g, ("nor_unit", "nand_page", "nand_block_pages", "nand_blocks"), "geometry")
        self.geometry = {
            "nor_unit": num(g.get("nor_unit", fmt.NOR_UNIT_DEFAULT), "geometry.nor_unit"),
            "nand_page": num(g.get("nand_page", fmt.NAND_PAGE_DEFAULT), "geometry.nand_page"),
            "nand_block_pages": num(g.get("nand_block_pages", fmt.NAND_BLOCK_PAGES_DEFAULT), "geometry.nand_block_pages"),
        }
        for k, v in self.geometry.items():
            if v <= 0:
                raise Refusal("E-CONFIG", "geometry.%s must be positive" % k)
        self.nand_blocks = num(g["nand_blocks"], "geometry.nand_blocks") if g.get("nand_blocks") is not None else None
        t = raw.get("tables", {})
        _only(t, ("source_file",), "tables")
        self.table_file = t.get("source_file")
        self.auto_slots = raw.get("auto_slots", True)
        if not isinstance(self.auto_slots, bool):
            raise Refusal("E-CONFIG", "auto_slots must be true or false")
        self.slots = {}
        for name, s in raw.get("slots", {}).items():
            _only(s, ("partition", "window", "offset"), "slots.%s" % name)
            if "partition" in s:
                if "window" in s or "offset" in s:
                    raise Refusal("E-CONFIG", "slots.%s: give either a partition or a window and offset" % name)
                self.slots[name] = {"partition": str(s["partition"])}
            elif "window" in s and "offset" in s:
                self.slots[name] = {"window": str(s["window"]), "offset": num(s["offset"], "slots.%s.offset" % name)}
            else:
                raise Refusal("E-CONFIG", "slots.%s: needs a partition, or a window and an offset" % name)
        self.windows = {}
        for w, d in raw.get("windows", {}).items():
            _only(d, ("base", "size"), "windows.%s" % w)
            if "base" not in d:
                raise Refusal("E-CONFIG", "windows.%s needs a base" % w)
            size = num(d["size"], "windows.%s.size" % w) if d.get("size") is not None else None
            if w != fmt.MAIN_WINDOW and size is None:
                raise Refusal("E-CONFIG", "windows.%s needs a size (only the main window %r takes its size from the table)" % (w, fmt.MAIN_WINDOW))
            self.windows[w] = {"base": num(d["base"], "windows.%s.base" % w), "size": size}
        b = raw.get("boot", {})
        _only(b, ("entry_file", "shim_offset", "flash_base"), "boot")
        self.entry_file = b.get("entry_file")
        self.shim_offset = num(b["shim_offset"], "boot.shim_offset") if b.get("shim_offset") is not None else None
        self.flash_base = num(b["flash_base"], "boot.flash_base") if b.get("flash_base") is not None else None
        if self.shim_offset is not None and not self.entry_file:
            raise Refusal("E-CONFIG", "boot.shim_offset needs boot.entry_file (the shim jumps to that image's entry)")
        s = raw.get("stamp")
        self.stamp = None
        if s is not None:
            _only(s, ("value", "files"), "stamp")
            if "value" not in s or not isinstance(s.get("files"), list) or not s["files"]:
                raise Refusal("E-CONFIG", "stamp needs a value and a non-empty list of files")
            v = s["value"]
            if isinstance(v, dict):
                _only(v, ("from_entry", "offset"), "stamp.value")
                if "from_entry" not in v:
                    raise Refusal("E-CONFIG", "stamp.value object needs from_entry")
                value = {"from_entry": str(v["from_entry"]), "offset": num(v.get("offset", 0), "stamp.value.offset")}
            else:
                value = num(v, "stamp.value") & 0xffffffff
            self.stamp = {"value": value, "files": [str(x) for x in s["files"]]}
        self.standalone = {}
        for out, name in raw.get("standalone", {}).items():
            if (not out or "/" in out or "\\" in out or out in (".", "..") or out in _RESERVED_OUT
                    or out in {w + ".bin" for w in self.windows}):
                raise Refusal("E-CONFIG", "standalone output name %r is not usable" % out)
            self.standalone[out] = str(name)
        f = raw.get("factory")
        self.factory_partition = None
        if f is not None:
            _only(f, ("partition",), "factory")
            self.factory_partition = str(f["partition"])
        n = raw.get("nand", {})
        _only(n, ("resource_partition", "font_partition"), "nand")
        self.nand_partition = n.get("resource_partition")
        self.font_partition = n.get("font_partition")
        self.fw_profile = _check_profile(raw.get("fw_profile", {}))
        c = raw.get("cores", {})
        _only(c, ("cp", "bth"), "cores")
        self.cores = {}
        for name, d in c.items():
            _only(d, ("image", "file"), "cores.%s" % name)
            if not d.get("image") or not isinstance(d["image"], str):
                raise Refusal("E-CONFIG", "cores.%s needs image (the name of one of the builder's output files)" % name)
            if name == "cp" and not d.get("file"):
                raise Refusal("E-CONFIG", "cores.cp needs file (the manifest entry whose slot gives the core's flash base)")
            if name == "bth" and "file" in d:
                raise Refusal("E-CONFIG", "cores.bth takes only image")
            self.cores[name] = {"image": d["image"], "file": d.get("file")}
        for w in self.windows:
            if w != fmt.MAIN_WINDOW and (w + ".bin") in _RESERVED_OUT | set(self.standalone):
                raise Refusal("E-CONFIG", "window name %r collides with another output file" % w)
        if "/" in "".join(self.windows) or any(not w or w in (".", "..") for w in self.windows):
            raise Refusal("E-CONFIG", "bad window name")


def load(path):
    if path is None:
        return Config({})
    try:
        with open(path, "rb") as f:
            raw = json.loads(f.read().decode("utf-8"))
    except (OSError, ValueError) as e:
        raise Refusal("E-CONFIG", "cannot read config %s: %s" % (os.path.basename(path), e))
    return Config(raw)
