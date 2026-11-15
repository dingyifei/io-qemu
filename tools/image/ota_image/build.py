# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Plan and write the run images for one OTA package.

Nothing here knows a firmware address or name.  Slots come from the
partition tables the application image carries (structural scan, see tables.py) or
from the config file; addresses of burn-mode 2 entries come from the
manifest; the entry shim follows the entry stub of the application image; the stamp
word is a user parameter.  `plan` touches no output; `write` creates a new
directory.
"""
import hashlib
import json
import os
import shutil

from .errors import Refusal
from . import entry as entry_mod
from . import fmt
from . import lfs
from . import profile as profile_mod
from . import tables
from .config import Config

TOOL = "ota_image 1"
SHIM_SIZE = 12


class Item:
    """One placed byte range in a window."""

    def __init__(self, name, window, offset, data, via, row=None, mode=None, standalone=False):
        self.name, self.window, self.offset, self.data, self.via = name, window, offset, data, via
        self.row, self.mode = row, mode
        self.end = offset + len(data)

    def label(self):
        return "%s@%s+%#x..%#x" % (self.name, self.window, self.offset, self.end)


def _sha(b):
    return hashlib.sha256(b).hexdigest()


def _image_of(it, kernel_offset):
    """Output file and offset inside it for a placed item."""
    if it.window != fmt.MAIN_WINDOW:
        return it.window + ".bin", it.offset
    if it.offset >= kernel_offset:
        return "nor.bin", it.offset - kernel_offset
    return "nor-low.bin", it.offset


def _find_tables(pkg, cfg):
    cands = []
    names = [cfg.table_file] if cfg.table_file else [e.name for e in pkg.entries if e.mode == fmt.MODE_TABLE]
    for n in names:
        e = pkg.by_name.get(n)
        if e is None:
            raise Refusal("E-CONFIG", "tables.source_file %s is not in the manifest" % n)
        if not tables.find_runs(e.data):
            continue
        linear, blocks = tables.scan(e.data, cfg.geometry, referenced_names=_referenced_rows(cfg), what=n)
        cands.append((n, linear, blocks))
    if not cands:
        raise Refusal("E-TABLE-MISSING", "no entry of the package carries partition tables (scanned %s)" % ", ".join(names))
    if len(cands) > 1:
        raise Refusal("E-TABLE-AMBIGUOUS", "partition tables found in %d entries (%s); name one with tables.source_file"
                      % (len(cands), ", ".join(c[0] for c in cands)))
    name, linear, blocks = cands[0]
    return (name, tables.NorTable(linear, cfg.geometry["nor_unit"]),
            tables.BlockTable(blocks, cfg.geometry["nand_page"], cfg.geometry["nand_block_pages"]))


def _referenced_rows(cfg):
    names = [s["partition"] for s in cfg.slots.values() if "partition" in s]
    if cfg.factory_partition:
        names.append(cfg.factory_partition)
    return names


def _auto_row(entry, nor):
    stem = entry.name.rsplit(".", 1)[0]
    tokens = stem.split("_")
    hits = [r for r in nor.rows if r["name"] in tokens]
    if not hits:
        raise Refusal("E-SLOT-NONE", "entry %s: no partition-table row is named by a part of its file name; give it a slot in the config (rows: %s)"
                      % (entry.name, " ".join(r["name"] for r in nor.rows)))
    if len(hits) > 1:
        raise Refusal("E-SLOT-AMBIGUOUS", "entry %s: file name parts match %d rows (%s); give it a slot in the config"
                      % (entry.name, len(hits), " ".join(h["name"] for h in hits)))
    row = hits[0]
    sib = [r["name"] for r in nor.rows if r is not row and r["name"].startswith(row["name"] + "_")]
    if sib:
        raise Refusal("E-SLOT-AMBIGUOUS", "entry %s: row %s has sibling rows (%s), so the choice is not the builder's to make; give the slot in the config"
                      % (entry.name, row["name"], " ".join(sib)))
    return row


def _window_for(addr, cfg, nor):
    hits = []
    for w, d in cfg.windows.items():
        size = nor.chip_size if (w == fmt.MAIN_WINDOW and d["size"] is None) else d["size"]
        if d["base"] <= addr < d["base"] + size:
            hits.append((w, addr - d["base"]))
    if not hits:
        raise Refusal("E-WINDOW", "address %#x lies in no window of the config (windows: %s)"
                      % (addr, ", ".join("%s@%#x" % (w, d["base"]) for w, d in cfg.windows.items()) or "none"))
    if len(hits) > 1:
        raise Refusal("E-WINDOW", "address %#x lies in %d windows of the config" % (addr, len(hits)))
    return hits[0]


def plan(pkg, cfg, nand_package=None, nand_image=None, factory_blob=None, font_files=None):
    """Return (outputs {relpath: bytes}, report, profile).  Reads inputs, writes nothing."""
    pkg.load_all()
    steps = []
    steps.append({"id": "validate-entries", "status": "ok",
                  "detail": "%d entries checked against the manifest size and md5" % len(pkg.entries)})
    # ---- same release ---------------------------------------------------
    if nand_package is not None:
        nand_package.load_all()
        a, b = pkg.filesystem_signature(), nand_package.filesystem_signature()
        if a != b:
            sa, sb = set(a), set(b)
            diff = sorted({x[0] for x in sa ^ sb})
            raise Refusal("E-MIXED-RELEASE", "the NAND file set of %s differs from the one of %s in %d path(s): %s"
                          % (nand_package.label, pkg.label, len(diff), ", ".join(diff)))
        steps.append({"id": "same-release", "status": "ok", "detail": "NAND package carries the same file-system entries"})
    # ---- tables ---------------------------------------------------------
    names = set(pkg.by_name)
    for what, used in (("slots", cfg.slots), ("standalone", cfg.standalone.values()), ("stamp.files", (cfg.stamp or {}).get("files", ())),
                       ("boot.entry_file", [cfg.entry_file] if cfg.entry_file else [])):
        for n in used:
            if n not in names:
                raise Refusal("E-CONFIG", "%s: %s is not an entry of this package's manifest" % (what, n))
    table_name, nor, nand = _find_tables(pkg, cfg)
    steps.append({"id": "partition-tables", "status": "ok",
                  "detail": "structural scan of %s: linear table (%d rows) and block table (%d rows)" % (table_name, len(nor.rows), len(nand.rows))})
    items = []
    entries_report = {}
    open_questions = []

    def erep(e):
        return entries_report.setdefault(e.name, {"name": e.name, "burn_mode": e.mode, "size": e.size, "md5": e.md5,
                                                   "validated": True, "placements": []})

    # ---- burn mode 1: slots from the table or the config ----------------
    row_owner = {}
    for e in [x for x in pkg.entries if x.mode == fmt.MODE_TABLE]:
        slot = cfg.slots.get(e.name)
        if slot is not None and "window" in slot:
            if slot["window"] not in cfg.windows and slot["window"] != fmt.MAIN_WINDOW:
                raise Refusal("E-CONFIG", "slots.%s: window %s is not declared in windows" % (e.name, slot["window"]))
            it = Item(e.name, slot["window"], slot["offset"], e.data, "config window slot", mode=e.mode)
            via = "config"
        else:
            if slot is not None:
                row = nor.by_name.get(slot["partition"])
                if row is None:
                    raise Refusal("E-SLOT-NONE", "slots.%s: the table has no row %s (rows: %s)" % (e.name, slot["partition"], " ".join(r["name"] for r in nor.rows)))
                via = "config"
            elif cfg.auto_slots:
                row = _auto_row(e, nor)
                via = "name-token (inferred)"
            else:
                raise Refusal("E-SLOT-NONE", "entry %s has no slot in the config and auto_slots is off" % e.name)
            if row["name"] in row_owner:
                raise Refusal("E-SLOT-AMBIGUOUS", "entries %s and %s both map to row %s" % (row_owner[row["name"]], e.name, row["name"]))
            row_owner[row["name"]] = e.name
            if len(e.data) > row["size"]:
                raise Refusal("E-SLOT-FIT", "entry %s (%d bytes) does not fit row %s (%d bytes)" % (e.name, len(e.data), row["name"], row["size"]))
            it = Item(e.name, fmt.MAIN_WINDOW, row["offset"], e.data, "table row %s (%s)" % (row["name"], via), row=row, mode=e.mode)
        items.append(it)
    # ---- burn mode 2: absolute addresses --------------------------------
    for e in [x for x in pkg.entries if x.mode == fmt.MODE_ABSOLUTE]:
        for addr in e.addresses():
            w, off = _window_for(addr, cfg, nor)
            items.append(Item(e.name, w, off, e.data, "burn address %#x" % addr, mode=e.mode))
    # ---- factory blob ---------------------------------------------------
    if factory_blob is not None:
        if not cfg.factory_partition:
            raise Refusal("E-CONFIG", "a factory blob needs factory.partition in the config")
        row = nor.by_name.get(cfg.factory_partition)
        if row is None:
            raise Refusal("E-CONFIG", "factory.partition %s is not a row of the table" % cfg.factory_partition)
        if len(factory_blob) > row["size"]:
            raise Refusal("E-SLOT-FIT", "factory blob (%d bytes) does not fit row %s (%d bytes)" % (len(factory_blob), row["name"], row["size"]))
        items.append(Item("factory-blob", fmt.MAIN_WINDOW, row["offset"], factory_blob, "table row %s (user blob)" % row["name"]))
        steps.append({"id": "factory-data", "status": "user blob placed", "detail": "%d bytes at row %s" % (len(factory_blob), row["name"])})
    else:
        steps.append({"id": "factory-data", "status": "blank", "detail": "no factory blob given; the factory range stays erased (0xff)"})
    # ---- entry shim -----------------------------------------------------
    shim_info, shim = None, None
    kernel_offset = 0
    if cfg.entry_file:
        ee = pkg.by_name.get(cfg.entry_file)
        if ee is None:
            raise Refusal("E-CONFIG", "boot.entry_file %s is not in the manifest" % cfg.entry_file)
        placed = [i for i in items if i.name == ee.name and i.window == fmt.MAIN_WINDOW]
        if len(placed) != 1:
            raise Refusal("E-CONFIG", "boot.entry_file %s must be placed exactly once in the main window" % ee.name)
        stub = entry_mod.decode_stub(ee.data, ee.name)
        kernel_offset = placed[0].offset
        if cfg.flash_base is not None:
            lo = cfg.flash_base + kernel_offset
            if not (lo <= (stub["literal"] & ~1) < lo + len(ee.data)):
                raise Refusal("E-ENTRY-RANGE", "entry literal %#x lies outside the image's flash view [%#x, %#x)" % (stub["literal"], lo, lo + len(ee.data)))
        shim_info = dict(stub)
        shim_info.update({"entry_file": ee.name, "kernel_offset": kernel_offset})
        if cfg.shim_offset is not None:
            shim = entry_mod.make_shim(stub["register"], stub["literal"])
            if cfg.shim_offset + SHIM_SIZE > kernel_offset:
                raise Refusal("E-SHIM-RANGE", "the shim at %#x..%#x must end at or below the kernel offset %#x (launcher rule: the TEE image sits below the application image)"
                              % (cfg.shim_offset, cfg.shim_offset + SHIM_SIZE, kernel_offset))
            items.append(Item("tee-shim", fmt.MAIN_WINDOW, cfg.shim_offset, shim, "boot.shim_offset"))
            shim_info["shim_offset"] = cfg.shim_offset
            steps.append({"id": "entry-shim", "status": "generated",
                          "detail": "shim loads the entry literal %#x decoded from %s +%#x (ldr at +%#x)" % (stub["literal"], ee.name, stub["literal_offset"], stub["stub_offset"])})
    # ---- stamp (labelled firmware-side workaround) ---------------------
    stamped = []
    stamp_value = None
    if cfg.stamp:
        value = cfg.stamp["value"]
        stamp_source = "the config"
        if isinstance(value, dict):
            src = pkg.by_name.get(value["from_entry"])
            if src is None or value["offset"] < 0 or value["offset"] + 4 > len(src.data):
                raise Refusal("E-CONFIG", "stamp.value: no word at %s +%#x in the package" % (value["from_entry"], value["offset"]))
            value = int.from_bytes(src.data[value["offset"]:value["offset"] + 4], "little")
            stamp_source = "the package (%s +%#x)" % (cfg.stamp["value"]["from_entry"], cfg.stamp["value"]["offset"])
        for n in cfg.stamp["files"]:
            if n not in pkg.by_name:
                raise Refusal("E-CONFIG", "stamp.files: %s is not in the manifest" % n)
        for it in items:
            if it.name in cfg.stamp["files"]:
                img, img_off = _image_of(it, kernel_offset)
                it.data = _stamp(it.data, value, it.name, stamped, img, img_off, it.window, it.offset)
                it.end = it.offset + len(it.data)
        stamp_value = value
        steps.append({"id": "stamp-workaround", "status": "applied",
                      "detail": "LABELLED STEP: word %#010x (taken from %s) written over a blank first word of %s. A firmware-side workaround: what writes this word on hardware is not established." % (value, stamp_source, ", ".join(cfg.stamp["files"]))})
    else:
        steps.append({"id": "stamp-workaround", "status": "not requested", "detail": "no stamp in the config; first words are the manifest bytes"})
    unstamped = ["%s=0x%08x" % (i.name, int.from_bytes(i.data[:4], "little")) for i in items
                 if i.mode == fmt.MODE_TABLE and len(i.data) >= 4 and (not cfg.stamp or i.name not in cfg.stamp["files"])]
    steps.append({"id": "stamp-decision", "status": "recorded",
                  "detail": "table-slot images left with their own first word: %s" % (", ".join(unstamped) or "none")})
    # ---- overlaps ------------------------------------------------------
    for w in {i.window for i in items}:
        win = sorted([i for i in items if i.window == w], key=lambda i: (i.offset, i.end))
        limit = nor.chip_size if w == fmt.MAIN_WINDOW else cfg.windows[w]["size"]
        for a, b in zip(win, win[1:]):
            if b.offset < a.end:
                raise Refusal("E-OVERLAP", "%s overlaps %s by %d bytes in window %s" % (a.label(), b.label(), min(a.end, b.end) - b.offset, w))
        for i in win:
            if i.end > limit:
                raise Refusal("E-OVERLAP", "%s ends beyond the window size %#x" % (i.label(), limit))
    steps.append({"id": "overlap-check", "status": "ok", "detail": "%d placed ranges, no overlap, all inside their windows" % len(items)})
    # ---- open question: absolute ranges inside a table row ---------------
    for it in items:
        if it.mode != fmt.MODE_ABSOLUTE or it.window != fmt.MAIN_WINDOW:
            continue
        for r in nor.rows:
            if it.offset < r["end"] and it.end > r["offset"]:
                occ = [x for x in items if x.row is r]
                open_questions.append({
                    "id": "absolute-range-inside-table-row", "entry": it.name, "range": [it.offset, it.end],
                    "row": r["name"], "row_range": [r["offset"], r["end"]],
                    "row_files": [{"name": x.name, "range": [x.offset, x.end]} for x in occ],
                    "byte_overlap_with_row_files": sum(max(0, min(it.end, x.end) - max(it.offset, x.offset)) for x in occ),
                    "decision": "none taken: both ranges are placed as the package states them; which has authority is not established"})
    # ---- assemble images -------------------------------------------------
    outputs, images = {}, []
    wins = sorted({i.window for i in items})
    for w in wins:
        win = [i for i in items if i.window == w and i.name != "tee-shim"]
        if w == fmt.MAIN_WINDOW:
            hi = [i for i in win if i.offset >= kernel_offset]
            lo = [i for i in win if i.offset < kernel_offset]
            for i in lo:
                if i.end > kernel_offset:
                    raise Refusal("E-OVERLAP", "%s straddles the kernel offset %#x" % (i.label(), kernel_offset))
            if hi:
                end = max(i.end for i in hi)
                buf = bytearray(b"\xff" * (end - kernel_offset))
                for i in hi:
                    buf[i.offset - kernel_offset:i.end - kernel_offset] = i.data
                outputs["nor.bin"] = bytes(buf)
                images.append({"file": "nor.bin", "window": w, "window_offset": kernel_offset, "size": len(buf)})
            if lo:
                end = max(i.end for i in lo)
                buf = bytearray(b"\xff" * end)
                for i in lo:
                    buf[i.offset:i.end] = i.data
                outputs["nor-low.bin"] = bytes(buf)
                images.append({"file": "nor-low.bin", "window": w, "window_offset": 0, "size": len(buf),
                               "note": "ranges below the kernel offset; the current launcher has no loader for them"})
        elif win:
            end = max(i.end for i in win)
            buf = bytearray(b"\xff" * end)
            for i in win:
                buf[i.offset:i.end] = i.data
            outputs[w + ".bin"] = bytes(buf)
            images.append({"file": w + ".bin", "window": w, "window_offset": 0, "size": len(buf)})
    if shim is not None:
        outputs["tee-shim.bin"] = shim
        images.append({"file": "tee-shim.bin", "window": fmt.MAIN_WINDOW, "window_offset": cfg.shim_offset, "size": len(shim)})
    # ---- the whole main NOR chip, from offset 0 (the machine property nor-image) ----
    main_items = [i for i in items if i.window == fmt.MAIN_WINDOW]
    if main_items:
        full = bytearray(b"\xff" * nor.chip_size)
        for i in main_items:
            full[i.offset:i.end] = i.data
        outputs["nor-full.bin"] = bytes(full)
        images.append({"file": "nor-full.bin", "window": fmt.MAIN_WINDOW, "window_offset": 0, "size": len(full),
                       "note": "the whole chip: every placed range, erased (0xff) elsewhere; load with the machine property nor-image"})
    # ---- stand-alone core images ---------------------------------------
    for out, name in cfg.standalone.items():
        e = pkg.by_name.get(name)
        if e is None:
            raise Refusal("E-CONFIG", "standalone %s: %s is not in the manifest" % (out, name))
        data = e.data
        if cfg.stamp and name in cfg.stamp["files"]:
            data = _stamp(data, stamp_value, name, stamped, out, 0, None, 0)
        outputs[out] = data
        images.append({"file": out, "window": None, "window_offset": 0, "size": len(data), "source_entry": name})
    # ---- NAND -----------------------------------------------------------
    fs_entries = [e for e in pkg.entries if e.mode == fmt.MODE_FILESYSTEM]
    nand_report = None
    if fs_entries:
        if not cfg.nand_partition:
            raise Refusal("E-CONFIG", "the package has %d file-system entries; name the NAND partition that holds them in nand.resource_partition (rows: %s)"
                          % (len(fs_entries), " ".join(r["name"] for r in nand.rows)))
        row = nand.by_name.get(cfg.nand_partition)
        if row is None:
            raise Refusal("E-CONFIG", "nand.resource_partition %s is not a row of the block table (rows: %s)" % (cfg.nand_partition, " ".join(r["name"] for r in nand.rows)))
        total = nand.total_blocks(cfg.nand_blocks)
        bs = nand.block_size
        files = {e.path: e.data for e in fs_entries}
        if nand_image is not None:
            flat = _check_nand_image(nand_image, total, bs, row, nand.page, files)
            how = "existing image checked against the manifest"
        else:
            try:
                part = lfs.build_image(files, bs, row["blocks"], nand.page)
            except lfs.LfsError as e:
                raise Refusal("E-NAND-FIT", "the file-system files do not fit partition %s (%d blocks): %s" % (row["name"], row["blocks"], e))
            flat = bytearray(b"\xff" * (total * bs))
            flat[row["first_block"] * bs:(row["first_block"] + row["blocks"]) * bs] = part
            flat = bytes(flat)
            how = "littlefs partition built in the resource partition"
        if font_files:
            if not cfg.font_partition:
                raise Refusal("E-CONFIG", "font files were given; name the NAND partition for them in nand.font_partition")
            frow = nand.by_name.get(cfg.font_partition)
            if frow is None or frow is row:
                raise Refusal("E-CONFIG", "nand.font_partition %r is not a block-table row distinct from the resource partition" % cfg.font_partition)
            try:
                fpart = lfs.build_image(font_files, bs, frow["blocks"], nand.page)
            except lfs.LfsError as e:
                raise Refusal("E-NAND-FIT", "the font files do not fit partition %s: %s" % (frow["name"], e))
            flat = bytearray(flat)
            flat[frow["first_block"] * bs:(frow["first_block"] + frow["blocks"]) * bs] = fpart
            flat = bytes(flat)
            steps.append({"id": "fonts", "status": "user input", "detail": "%d font file(s) from the user in partition %s: a declared input that is not in the package; glyph shapes differ from the device" % (len(font_files), frow["name"])})
        outputs["nand/nand-data.img"] = flat
        images.append({"file": "nand/nand-data.img", "window": None, "window_offset": 0, "size": len(flat)})
        for e in fs_entries:
            erep(e)["placements"].append({"image": "nand/nand-data.img", "file_system_path": e.path, "length": e.size,
                                          "partition": row["name"]})
        nand_report = {"partition": row["name"], "first_block": row["first_block"], "blocks": row["blocks"], "block_size": bs,
                       "page_size": nand.page, "total_blocks": total, "files": len(fs_entries), "how": how}
        steps.append({"id": "nand-image", "status": "ok", "detail": "%d files in partition %s (%s)" % (len(fs_entries), row["name"], how)})
    # ---- report ---------------------------------------------------------
    for it in items:
        if it.name in ("tee-shim", "factory-blob"):
            continue
        img, img_off = _image_of(it, kernel_offset)
        erep(pkg.by_name[it.name])["placements"].append({
            "image": img, "image_offset": img_off, "window": it.window, "window_offset": it.offset,
            "length": len(it.data), "end": it.end, "via": it.via})
    for out, name in cfg.standalone.items():
        erep(pkg.by_name[name])["placements"].append({"image": out, "window": None, "window_offset": 0, "image_offset": 0,
                                                       "length": len(outputs[out]), "via": "standalone copy"})
    for e in pkg.entries:
        erep(e)
    for img in images:
        img["sha256"] = _sha(outputs[img["file"]])
    first_words = {}
    for it in items:
        if it.mode == fmt.MODE_TABLE and len(it.data) >= 4:
            first_words[it.name] = "0x%08x" % int.from_bytes(it.data[:4], "little")
    report = {
        "report_version": 1, "tool": TOOL,
        "package": {"label": pkg.label, "kind": pkg.kind, "manifest_sha256": pkg.manifest_sha256, "entries": len(pkg.entries)},
        "steps": steps,
        "tables": {"source_entry": table_name,
                   "linear": {"table_offset": nor.file_offset, "unit": nor.unit, "chip_size": nor.chip_size,
                              "rows": [{k: r[k] for k in ("name", "offset", "size", "end", "raw_start", "raw_count")} for r in nor.rows]},
                   "block": {"table_offset": nand.file_offset, "page": nand.page, "block_pages": nand.block_pages, "total_blocks": nand.total_blocks(cfg.nand_blocks),
                             "rows": [{k: r[k] for k in ("name", "first_block", "blocks", "raw_start", "raw_count")} for r in nand.rows]}},
        "entries": [entries_report[e.name] for e in pkg.entries],
        "stamped_words": stamped,
        "slot_first_words_after_build": first_words,
        "entry_stub": shim_info,
        "nand": nand_report,
        "images": images,
        "open_questions": open_questions,
    }
    nor_full_size = len(outputs["nor-full.bin"]) if "nor-full.bin" in outputs else None
    derived, derive_notes = profile_mod.derive(nor, nand, nand_report, shim_info, kernel_offset, cfg.shim_offset, nor_full_size)
    fw_profile = profile_mod.merge(derived, cfg.fw_profile)
    steps.append({"id": "fw-profile", "status": "written",
                  "detail": "fw-profile.json holds %d key(s): %d derived from the package structure, %d from the config%s; "
                            "fw-profile.template.json lists the keys only the user can supply" % (
                                len(fw_profile), len([k for k in fw_profile if k in derived and k not in cfg.fw_profile]), len(cfg.fw_profile),
                                ("; " + "; ".join(derive_notes)) if derive_notes else "")})
    profile = _profile(pkg, cfg, nor, nand, shim_info, kernel_offset, images, stamped, nand_report, outputs, items)
    outputs["build-report.json"] = (json.dumps(report, indent=2, sort_keys=True) + "\n").encode()
    outputs["image-profile.json"] = (json.dumps(profile, indent=2, sort_keys=True) + "\n").encode()
    outputs["fw-profile.json"] = (json.dumps(fw_profile, indent=2, sort_keys=True) + "\n").encode()
    outputs["fw-profile.template.json"] = profile_mod.template(set(cfg.fw_profile))
    outputs["machine-properties.txt"] = (",".join("%s=%s" % kv for kv in sorted(profile["machine_properties"].items())) + "\n").encode()

    return outputs, report, profile


def _stamp(data, value, name, stamped, image, image_offset, window, window_offset):
    word = int.from_bytes(data[:4], "little") if len(data) >= 4 else None
    if word != fmt.BLANK_WORD:
        raise Refusal("E-STAMP", "%s: first word is %s, not blank; the stamp step only replaces an erased word"
                      % (name, "missing" if word is None else "%#010x" % word))
    stamped.append({"entry": name, "image": image, "image_offset": image_offset, "window": window, "window_offset": window_offset,
                    "before": "0x%08x" % word, "after": "0x%08x" % value, "label": "stamp-workaround"})
    return value.to_bytes(4, "little") + data[4:]


def _check_nand_image(path, total, bs, row, page, files):
    try:
        with open(path, "rb") as f:
            flat = f.read()
    except OSError as e:
        raise Refusal("E-NAND-IMAGE-MISMATCH", "cannot read the NAND image: %s" % e.strerror)
    if len(flat) != total * bs:
        raise Refusal("E-NAND-IMAGE-MISMATCH", "NAND image is %d bytes, this package's geometry needs %d" % (len(flat), total * bs))
    part = flat[row["first_block"] * bs:(row["first_block"] + row["blocks"]) * bs]
    try:
        got, _ = lfs.read_tree(part, bs, page, row["blocks"])
    except lfs.LfsError as e:
        raise Refusal("E-NAND-IMAGE-MISMATCH", "partition %s of the NAND image holds no readable file system: %s" % (row["name"], e))
    want = {p: hashlib.md5(d).hexdigest() for p, d in files.items()}
    have = {p: hashlib.md5(d).hexdigest() for p, d in got.items()}
    missing = sorted(set(want) - set(have))
    extra = sorted(set(have) - set(want))
    differ = sorted(p for p in want if p in have and want[p] != have[p])
    if missing or extra or differ:
        raise Refusal("E-NAND-IMAGE-MISMATCH", "the NAND image was built from a different release: %d file(s) differ (%s), %d missing (%s), %d unexpected (%s)"
                      % (len(differ), ", ".join(differ[:6]), len(missing), ", ".join(missing[:6]), len(extra), ", ".join(extra[:6])))
    return flat


def _profile(pkg, cfg, nor, nand, shim_info, kernel_offset, images, stamped, nand_report, outputs, plan_items):
    props = {}
    boot = None
    if shim_info:
        boot = {"entry_file": shim_info["entry_file"], "entry_literal": "0x%08x" % shim_info["literal"],
                "entry_stub_offset": shim_info["stub_offset"], "entry_literal_offset": shim_info["literal_offset"],
                "register": shim_info["register"]}
        props["ap-code-offset"] = "0x%x" % kernel_offset
        props["ap-entry"] = "0x%08x" % shim_info["literal"]
        if cfg.flash_base is not None:
            props["ap-flash-base"] = "0x%08x" % cfg.flash_base
        if cfg.shim_offset is not None:
            boot["shim_offset"] = cfg.shim_offset
            props["tee-image"] = "tee-shim.bin"
            props["tee-code-offset"] = "0x%x" % cfg.shim_offset
            if cfg.flash_base is not None:
                props["tee-flash-base"] = "0x%08x" % cfg.flash_base
                pc = cfg.flash_base + cfg.shim_offset + 1
                props["tee-entry"] = "0x%08x" % pc
                props["boot-pc"] = "0x%08x" % pc
                props["secure-boot"] = "on"
    if "nor-full.bin" in outputs:
        props["nor-image"] = "nor-full.bin"
    cp = cfg.cores.get("cp")
    if cp:
        if cp["image"] not in outputs:
            raise Refusal("E-CONFIG", "cores.cp.image %s is not one of the builder's output files" % cp["image"])
        if cfg.flash_base is None:
            raise Refusal("E-CONFIG", "cores.cp needs boot.flash_base (the core's flash base is that address plus its slot offset)")
        placed = [i for i in plan_items if i.name == cp["file"] and i.window == fmt.MAIN_WINDOW]
        if len(placed) != 1:
            raise Refusal("E-CONFIG", "cores.cp.file %s must be placed exactly once in the main window" % cp["file"])
        props["cp-image"] = cp["image"]
        props["cp-flash-base"] = "0x%08x" % (cfg.flash_base + placed[0].offset)
        props["cp-code-offset"] = "0x0"
    bth = cfg.cores.get("bth")
    if bth:
        if bth["image"] not in outputs:
            raise Refusal("E-CONFIG", "cores.bth.image %s is not one of the builder's output files" % bth["image"])
        props["bth-image"] = bth["image"]
    return {
        "profile_format": 1, "tool": TOOL,
        "package": {"label": pkg.label, "manifest_sha256": pkg.manifest_sha256},
        "nor": {"chip_size": nor.chip_size, "unit": nor.unit, "kernel_image": "nor.bin" if any(i["file"] == "nor.bin" for i in images) else None,
                "kernel_offset": kernel_offset,
                "partitions": [{k: r[k] for k in ("name", "offset", "size")} for r in nor.rows]},
        "nand": None if nand_report is None else {
            "image": "nand/nand-data.img", "page_size": nand.page, "block_size": nand.block_size, "total_blocks": nand_report["total_blocks"],
            "resource_partition": nand_report["partition"],
            "partitions": [{k: r[k] for k in ("name", "first_block", "blocks")} for r in nand.rows]},
        "boot": boot,
        "images": [{k: i[k] for k in ("file", "size", "sha256")} for i in images],
        "stamped_words": stamped,
        "machine_properties": props,
    }


def write(outputs, out):
    """Create the new output directory and write every file (read-only).

    The directory is created exclusively: if it appeared since check_out, that is E-OUT-EXISTS.  A failure while writing removes
    the half-written directory (it was created by this call) and is reported as E-OUT-WRITE."""
    out = os.path.abspath(out)
    try:
        os.makedirs(out, exist_ok=False)
    except FileExistsError:
        raise Refusal("E-OUT-EXISTS", "output path already exists; the builder writes only to a new directory")
    except OSError as ex:
        raise Refusal("E-OUT-WRITE", "cannot create the output directory %s: %s" % (out, ex.strerror or ex))
    try:
        for rel in sorted(outputs):
            p = os.path.join(out, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "xb") as f:
                f.write(outputs[rel])
            os.chmod(p, 0o444)
    except BaseException as ex:
        shutil.rmtree(out, ignore_errors=True)
        if isinstance(ex, OSError):
            raise Refusal("E-OUT-WRITE", "writing the output failed (%s); the half-written folder %s was removed" % (ex.strerror or ex, out))
        raise
    return out


def _resolved(path):
    """The absolute path with every symbolic link resolved in the part that exists (the path itself may not exist yet)."""
    ap = os.path.abspath(path)
    return os.path.join(os.path.realpath(os.path.dirname(ap)), os.path.basename(ap))


def _tool_tree():
    """The source tree that holds tools/image, when the tool runs from one (recognised by a file of the emulator), else None."""
    root = os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
    return root if os.path.isfile(os.path.join(root, "hw", "arm", "ours_fwprofile_core.h")) else None


def check_out(out, package_path):
    ap, pp = _resolved(out), os.path.realpath(package_path)
    if os.path.lexists(ap):
        raise Refusal("E-OUT-EXISTS", "output path already exists; the builder writes only to a new directory")
    if ap == pp or ap.startswith(pp + os.sep) or pp.startswith(ap + os.sep):
        raise Refusal("E-OUT-INSIDE", "output and package locations contain each other")
    tree = _tool_tree()
    if tree and (ap == tree or ap.startswith(tree + os.sep)):
        raise Refusal("E-OUT-INSIDE", "the output location is inside the source tree that holds this tool; choose a folder outside it")
