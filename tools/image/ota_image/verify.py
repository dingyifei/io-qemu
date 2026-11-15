# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Check a finished output directory against its package and its own report."""
import json
import os
import hashlib

from . import fmt
from . import lfs
from .errors import Refusal


def _load_report(out):
    path = os.path.join(out, "build-report.json")
    try:
        with open(path, "rb") as f:
            report = json.loads(f.read().decode())
    except OSError as ex:
        raise Refusal("E-VERIFY-REPORT", "cannot read %s: %s (is %s an output folder of the builder?)" % (path, ex.strerror or ex, out))
    except ValueError as ex:
        raise Refusal("E-VERIFY-REPORT", "%s is not valid JSON: %s" % (path, ex))
    try:
        report["package"]["manifest_sha256"]
        report["stamped_words"], report["images"], report["entries"]
        for img in report["images"]:
            img["file"], img["sha256"]
    except (KeyError, TypeError) as ex:
        raise Refusal("E-VERIFY-REPORT", "%s lacks the field %s" % (path, ex))
    return report


def verify(pkg, out):
    """Return a list of problem strings (empty = every slot equals its manifest file except the stamped words).

    A missing or unreadable build-report.json is a Refusal (E-VERIFY-REPORT); a missing or short image file is a problem
    that starts with E-IMAGE-MISSING or E-IMAGE-TRUNCATED."""
    pkg.load_all()
    report = _load_report(out)
    problems = []
    if report["package"]["manifest_sha256"] != pkg.manifest_sha256:
        problems.append("report was built from a different manifest")
    stamped = {}
    for s in report["stamped_words"]:
        stamped[(s["image"], s["image_offset"])] = s
    blobs = {}
    for img in report["images"]:
        p = os.path.join(out, img["file"])
        try:
            with open(p, "rb") as f:
                blobs[img["file"]] = f.read()
        except OSError as ex:
            problems.append("E-IMAGE-MISSING: %s cannot be read: %s" % (img["file"], ex.strerror or ex))
            continue
        if hashlib.sha256(blobs[img["file"]]).hexdigest() != img["sha256"]:
            problems.append("%s: sha256 differs from the report" % img["file"])
    for e in report["entries"]:
        ent = pkg.by_name.get(e["name"])
        if ent is None:
            problems.append("entry %s is not in the package" % e["name"])
            continue
        for pl in e["placements"]:
            if "file_system_path" in pl:
                continue
            blob = blobs.get(pl["image"])
            if blob is None:
                problems.append("%s: image %s missing" % (e["name"], pl["image"]))
                continue
            want = bytearray(ent.data)
            st = stamped.get((pl["image"], pl["image_offset"]))
            if st is not None and st["entry"] == e["name"]:
                want[:4] = int(st["after"], 16).to_bytes(4, "little")
            got = blob[pl["image_offset"]:pl["image_offset"] + len(want)]
            if len(got) < len(want):
                problems.append("E-IMAGE-TRUNCATED: %s is %d bytes; %s needs it to reach %d bytes" % (
                    pl["image"], len(blob), e["name"], pl["image_offset"] + len(want)))
                continue
            if bytes(want) != got:
                bad = next(i for i in range(len(want)) if want[i] != got[i])
                problems.append("%s at %s+%#x differs from the manifest file (first difference at byte %d)" % (e["name"], pl["image"], pl["image_offset"], bad))
    full = blobs.get("nor-full.bin")
    if full is not None:
        # the whole-chip image must equal the other main-window images laid at their window offsets (the entry shim last,
        # because the low image is erased where the shim goes) over an erased chip, byte for byte
        expect = bytearray(b"\xff" * len(full))
        main = [img for img in report["images"] if img.get("window") == fmt.MAIN_WINDOW and img["file"] != "nor-full.bin"]
        for img in sorted(main, key=lambda x: x["file"] == "tee-shim.bin"):
            if img["file"] not in blobs:
                continue
            off, data = img["window_offset"], blobs[img["file"]]
            if off + len(data) > len(expect):
                problems.append("%s reaches past the end of nor-full.bin" % img["file"])
                continue
            expect[off:off + len(data)] = data
        if bytes(expect) != full:
            first = next(i for i in range(len(full)) if expect[i] != full[i])
            problems.append("nor-full.bin differs from the images it should hold: first difference at offset %#x (%s)" % (
                first, "an erased byte was changed" if expect[first] == 0xff else "a placed byte was changed"))
    nand = report.get("nand")
    if nand:
        flat = blobs.get("nand/nand-data.img")
        bs = nand["block_size"]
        end = (nand["first_block"] + nand["blocks"]) * bs
        if flat is None:
            problems.append("E-IMAGE-MISSING: nand/nand-data.img is not among the images of the report")
            return problems
        if len(flat) < end:
            problems.append("E-IMAGE-TRUNCATED: nand/nand-data.img is %d bytes; the resource partition reaches %d bytes" % (len(flat), end))
            return problems
        part = flat[nand["first_block"] * bs:end]
        try:
            tree, _ = lfs.read_tree(part, bs, nand["page_size"], nand["blocks"])
        except lfs.LfsError as ex:
            problems.append("NAND resource partition unreadable: %s" % ex)
            tree = {}
        want = {e.path: e for e in pkg.entries if e.mode == fmt.MODE_FILESYSTEM}
        for p, e in want.items():
            if p not in tree:
                problems.append("NAND file %s missing" % p)
            elif tree[p] != e.data:
                problems.append("NAND file %s differs from the manifest file" % p)
        for p in tree:
            if p not in want:
                problems.append("NAND file %s is not in the manifest" % p)
    return problems
