# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Command line: build, verify, inspect.  Standard library only."""
import argparse
import json
import os
import sys

from .errors import Refusal
from . import build as build_mod
from . import config as config_mod
from . import entry as entry_mod
from . import fmt
from . import package as package_mod
from . import tables
from . import verify as verify_mod


def _summary(report):
    lines = ["package %s (manifest sha256 %s…)" % (report["package"]["label"], report["package"]["manifest_sha256"][:16])]
    for s in report["steps"]:
        lines.append("step %-18s %-18s %s" % (s["id"], s["status"], s["detail"]))
    for e in report["entries"]:
        for p in e["placements"]:
            where = p.get("file_system_path") and "fs:/%s" % p["file_system_path"] or "%s+%#x" % (p["image"], p["image_offset"])
            lines.append("entry %-30s mode %d %9d bytes md5 ok -> %s" % (e["name"], e["burn_mode"], e["size"], where))
    for s in report["stamped_words"]:
        lines.append("stamped %s +%#x (%s) %s -> %s [%s]" % (s["image"], s["image_offset"], s["entry"], s["before"], s["after"], s["label"]))
    for q in report["open_questions"]:
        lines.append("OPEN QUESTION %s: %s %s lies inside row %s %s; byte overlap with the row's files: %d; %s" % (
            q["id"], q["entry"], [hex(x) for x in q["range"]], q["row"], [hex(x) for x in q["row_range"]],
            q["byte_overlap_with_row_files"], q["decision"]))
    for i in report["images"]:
        lines.append("image %-20s %10d bytes sha256 %s" % (i["file"], i["size"], i["sha256"][:16]))
    return "\n".join(lines)


def cmd_build(a):
    cfg = config_mod.load(a.config)
    build_mod.check_out(a.out, a.package)
    pkg = package_mod.Package(a.package)
    nand_pkg = package_mod.Package(a.nand_package) if a.nand_package else None
    factory = None
    if a.factory_blob:
        with open(a.factory_blob, "rb") as f:
            factory = f.read()
    fonts = None
    if a.font_dir:
        fonts = {}
        for n in sorted(os.listdir(a.font_dir)):
            p = os.path.join(a.font_dir, n)
            if os.path.isfile(p):
                with open(p, "rb") as f:
                    fonts[n] = f.read()
        if not fonts:
            raise Refusal("E-CONFIG", "the font folder holds no files")
    outputs, report, _ = build_mod.plan(pkg, cfg, nand_package=nand_pkg, nand_image=a.nand_image, factory_blob=factory, font_files=fonts)
    build_mod.write(outputs, a.out)
    print(_summary(report))
    return 0


def cmd_verify(a):
    pkg = package_mod.Package(a.package)
    problems = verify_mod.verify(pkg, a.out)
    for p in problems:
        print("PROBLEM:", p)
    print("verify: %s" % ("FAILED, %d problem(s)" % len(problems) if problems else "ok"))
    return 1 if problems else 0


def cmd_inspect(a):
    cfg = config_mod.load(a.config)
    pkg = package_mod.Package(a.package)
    pkg.load_all()
    print("package %s: %d entries validated against size and md5" % (pkg.label, len(pkg.entries)))
    for e in pkg.entries:
        print("  %-32s mode %d %9d bytes addr %-22s path %s" % (e.name, e.mode, e.size, e.addr, e.path))
    name, nor, nand = build_mod._find_tables(pkg, cfg)
    print("tables found in %s: linear at %#x (unit %d, chip %#x), block at %#x" % (name, nor.file_offset, nor.unit, nor.chip_size, nand.file_offset))
    for r in nor.rows:
        print("  linear %-12s %#010x +%#x -> %#x" % (r["name"], r["offset"], r["size"], r["end"]))
    for r in nand.rows:
        print("  block  %-16s blocks %d..%d (%d)" % (r["name"], r["first_block"], r["first_block"] + r["blocks"] - 1, r["blocks"]))
    for e in pkg.entries:
        if e.mode == fmt.MODE_TABLE:
            try:
                s = entry_mod.decode_stub(e.data, e.name)
                print("  entry stub %-24s ldr at +%#x r%d literal at +%#x = %#010x" % (e.name, s["stub_offset"], s["register"], s["literal_offset"], s["literal"]))
            except Refusal as ex:
                print("  entry stub %-24s %s" % (e.name, ex))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="build_image.py", description="Build emulator run images from an OTA package.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="build images into a NEW output directory")
    b.add_argument("--package", required=True, help="package folder or ZIP (read only)")
    b.add_argument("--out", required=True, help="new output directory (must not exist)")
    b.add_argument("--config", help="user-filled JSON config (see README.md)")
    g = b.add_mutually_exclusive_group()
    g.add_argument("--nand-package", help="take the NAND file set from another package; refused unless it is the same release")
    g.add_argument("--nand-image", help="use an existing NAND image; refused unless it holds this package's files")
    b.add_argument("--factory-blob", help="optional factory data file (blank by default)")
    b.add_argument("--font-dir", help="optional folder of font files placed at the root of nand.font_partition (declared user input)")
    b.set_defaults(fn=cmd_build)
    v = sub.add_parser("verify", help="compare an output directory with its package")
    v.add_argument("--package", required=True)
    v.add_argument("--out", required=True)
    v.set_defaults(fn=cmd_verify)
    i = sub.add_parser("inspect", help="validate a package and print tables and entry stubs; writes nothing")
    i.add_argument("--package", required=True)
    i.add_argument("--config")
    i.set_defaults(fn=cmd_inspect)
    a = ap.parse_args(argv)
    try:
        return a.fn(a)
    except Refusal as e:
        print(str(e), file=sys.stderr)
        return 3
