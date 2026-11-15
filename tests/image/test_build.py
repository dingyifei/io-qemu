# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Host tests of the OTA image builder on synthetic packages (random bytes made in fixtures.py)."""
import contextlib
import hashlib
import io
import json
import os
import random
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "image"))
import fixtures as fx  # noqa: E402
from ota_image import build as B, cli, config as C, entry, fmt, lfs, package as P, profile as PROFILE  # noqa: E402
from ota_image.errors import Refusal  # noqa: E402


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="otaimg-")
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.n = 0

    def path(self, name):
        return os.path.join(self.tmp, name)

    def package(self, seed=1, files=None, manifest=None, as_zip=False, **ap):
        self.n += 1
        files = files if files is not None else fx.make_release(seed, **ap)
        p = self.path("pkg%d%s" % (self.n, ".zip" if as_zip else ""))
        fx.write_package(p, files, manifest, as_zip=as_zip)
        return p, files

    def build(self, pkg_path, cfg=None, **kw):
        pkg = P.Package(pkg_path)
        c = C.Config(cfg if cfg is not None else fx.base_config())
        outputs, report, profile = B.plan(pkg, c, **kw)
        return outputs, report, profile

    def refused(self, code, pkg_path, cfg=None, **kw):
        with self.assertRaises(Refusal) as cm:
            self.build(pkg_path, cfg, **kw)
        self.assertEqual(cm.exception.code, code, str(cm.exception))
        return str(cm.exception)


def expected_nor(files, stamped=True):
    """Rebuild nor.bin from the fixture layout (known here, not read from the report)."""
    row = {n: (s, l) for n, s, l in fx.NOR_ROWS}
    kernel = row["main"][0]
    core = fx.STAMP.to_bytes(4, "little") + files["fw_core.bin"][4:] if stamped else files["fw_core.bin"]
    placed = [(row["main"][0], files["fw_main.bin"]), (row["core"][0], core), (row["audio"][0], files["fw_audio.bin"]),
              (fx.MAIN_WINDOW_BASE + 0x6c000 - fx.MAIN_WINDOW_BASE, files["cfg.json"])]
    end = max(o + len(d) for o, d in placed)
    buf = bytearray(b"\xff" * (end - kernel))
    for o, d in placed:
        buf[o - kernel:o - kernel + len(d)] = d
    return bytes(buf)


class SlotsAreTheManifestFiles(Base):
    """Acceptance (a): every slot byte-compares to its manifest file except the listed stamped words."""

    def test_nor_image_equals_the_rebuilt_layout(self):
        p, files = self.package(1)
        out, report, profile = self.build(p)
        self.assertEqual(out["nor.bin"], expected_nor(files))

    def test_every_placement_in_the_report_matches_its_file_except_stamped_words(self):
        p, files = self.package(2)
        out, report, _ = self.build(p)
        stamped = {(s["image"], s["image_offset"]) for s in report["stamped_words"]}
        seen = 0
        for e in report["entries"]:
            for pl in e["placements"]:
                if "file_system_path" in pl:
                    continue
                data = files[e["name"]]
                got = out[pl["image"]][pl["image_offset"]:pl["image_offset"] + len(data)]
                if (pl["image"], pl["image_offset"]) in stamped:
                    self.assertEqual(got[:4], fx.STAMP.to_bytes(4, "little"))
                    self.assertEqual(got[4:], data[4:])
                else:
                    self.assertEqual(got, data, e["name"])
                seen += 1
        self.assertEqual(seen, 9)        # 5 table slots + 1 standalone copy + cfg.json twice + plug.dll
        self.assertEqual(sorted(s["entry"] for s in report["stamped_words"]), ["fw_core.bin", "fw_core.bin", "fw_side.bin"])

    def test_low_image_shim_standalone_and_side_window(self):
        p, files = self.package(3)
        out, report, _ = self.build(p)
        low = out["nor-low.bin"]
        bootb = [r for r in fx.NOR_ROWS if r[0] == "bootb"][0]
        self.assertEqual(low[bootb[1]:bootb[1] + len(files["fw_boot.bin"])], files["fw_boot.bin"])
        self.assertEqual(out["core.bin"], fx.STAMP.to_bytes(4, "little") + files["fw_core.bin"][4:])
        side = out["side.bin"]
        self.assertEqual(side[:4], fx.STAMP.to_bytes(4, "little"))
        self.assertEqual(side[4:len(files["fw_side.bin"])], files["fw_side.bin"][4:])
        self.assertEqual(side[0xa000:0xa000 + len(files["cfg.json"])], files["cfg.json"])
        self.assertEqual(side[0xc000:0xc000 + len(files["plug.dll"])], files["plug.dll"])
        self.assertEqual(side[len(files["fw_side.bin"]):0xa000], b"\xff" * (0xa000 - len(files["fw_side.bin"])))

    def test_deterministic_and_zip_equals_folder(self):
        p, files = self.package(4)
        z, _ = self.package(4, files=files, as_zip=True)
        a = self.build(p)[0]
        b = self.build(p)[0]
        c = self.build(z)[0]
        self.assertEqual(a, b)
        self.assertEqual({k: v for k, v in a.items() if k not in ("build-report.json", "image-profile.json")},
                         {k: v for k, v in c.items() if k not in ("build-report.json", "image-profile.json")})

    def test_nand_files_read_back_with_the_independent_reader(self):
        p, files = self.package(5)
        out, report, _ = self.build(p)
        bs = fx.BLOCK
        row = [r for r in fx.NAND_ROWS if r[0] == "resa"][0]
        flat = out["nand/nand-data.img"]
        self.assertEqual(len(flat), fx.NAND_TOTAL_BLOCKS * bs)
        part = flat[row[1] * bs:(row[1] + row[2]) * bs]
        tree, _ = lfs.read_tree(part, bs, fx.NAND_PAGE, row[2])
        self.assertEqual(tree, {"res1.bin": files["res1.bin"], "sub/res2.bin": files["res2.bin"],
                                "sub/deep/er/res3.bin": files["res3.bin"], "empty.bin": b""})
        # everything outside the resource partition is erased
        self.assertEqual(set(flat[:row[1] * bs]), {0xff})
        self.assertEqual(set(flat[(row[1] + row[2]) * bs:]), {0xff})

    def test_blank_factory_and_blob(self):
        p, files = self.package(6)
        out, _, _ = self.build(p)
        tail = [r for r in fx.NOR_ROWS if r[0] == "tail"][0]
        self.assertLess(len(out["nor.bin"]), tail[1] - 0x16000)      # the factory range is not part of any image: blank
        cfg = fx.base_config(factory={"partition": "tail"})
        out2, report, _ = self.build(p, cfg, factory_blob=b"\x11" * 100)
        tail = [r for r in fx.NOR_ROWS if r[0] == "tail"][0]
        kernel = [r for r in fx.NOR_ROWS if r[0] == "main"][0][1]
        self.assertEqual(out2["nor.bin"][tail[1] - kernel:tail[1] - kernel + 100], b"\x11" * 100)
        self.assertEqual(out2["nor.bin"][:tail[1] - kernel], out["nor.bin"] + b"\xff" * (tail[1] - kernel - len(out["nor.bin"])))

    def test_fw_profile_is_written_from_the_config_and_validated(self):
        p, _ = self.package(7)
        prof = {"area.key": "0x1000", "other-key": [1, "0x20"]}
        out, report, _ = self.build(p, fx.base_config(fw_profile=prof))
        got = json.loads(out["fw-profile.json"].decode())
        self.assertTrue(all(got[k] == v for k, v in prof.items()))        # the user's keys come through unchanged
        self.assertIn("nor.chip_size", got)                              # and the derived keys sit beside them
        self.assertEqual(json.loads(self.build(p)[0]["fw-profile.json"].decode()),
                         {k: v for k, v in got.items() if k not in prof})
        for bad in ({"Bad": 1}, {"k": -1}, {"k": 1.5}, {"k": {"n": 1}}, {"k": list(range(17))}, {"k": 'a"b'}, {"k": True}):
            with self.assertRaises(Refusal):
                self.build(p, fx.base_config(fw_profile=bad))

    def test_font_files_are_a_labelled_user_input(self):
        p, _ = self.package(7)
        fonts = {"a.ttf": b"F" * 5000, "b.ttf": b"G" * 70}
        out, report, _ = self.build(p, font_files=fonts)
        row = [r for r in fx.NAND_ROWS if r[0] == "fonts"][0]
        part = out["nand/nand-data.img"][row[1] * fx.BLOCK:(row[1] + row[2]) * fx.BLOCK]
        tree, _ = lfs.read_tree(part, fx.BLOCK, fx.NAND_PAGE, row[2])
        self.assertEqual(tree, fonts)
        self.assertTrue(any(s["id"] == "fonts" and s["status"] == "user input" for s in report["steps"]))


class DerivedPartitions(Base):
    """Acceptance (b): derived offsets match an expected-values file that is read at run time, never from source."""

    def check(self, pkg_path, expect, cfg):
        pkg = P.Package(pkg_path)
        pkg.load_all()
        name, nor, nand = B._find_tables(pkg, C.Config(cfg))
        got_nor = {r["name"]: (r["offset"], r["size"], r["end"]) for r in nor.rows}
        got_nand = {r["name"]: (r["first_block"], r["blocks"]) for r in nand.rows}
        want_nor = {r["name"]: (int(r["start"], 0), int(r["length"], 0), int(r["end"], 0)) for r in expect["nor"]}
        want_nand = {r["name"]: (r["first_block"], r["blocks"]) for r in expect["nand"]}
        self.assertEqual(got_nor, want_nor)
        self.assertEqual(got_nand, want_nand)

    def test_synthetic_expected_file(self):
        p, _ = self.package(8)
        exp = self.path("expect.json")
        with open(exp, "w") as f:
            json.dump({"nor": [{"name": n, "start": hex(s), "length": hex(l), "end": hex(s + l)} for n, s, l in fx.NOR_ROWS],
                       "nand": [{"name": n, "first_block": b, "blocks": c} for n, b, c in fx.NAND_ROWS]}, f)
        with open(exp) as f:
            self.check(p, json.load(f), fx.base_config())

    @unittest.skipUnless(os.environ.get("OTAIMAGE_EXPECT_FILE"), "set OTAIMAGE_EXPECT_FILE to a private JSON file {package, nor, nand}")
    def test_real_package_against_private_expected_file(self):
        with open(os.environ["OTAIMAGE_EXPECT_FILE"]) as f:
            expect = json.load(f)
        self.check(expect["package"], expect, {})


class EntryShim(Base):
    """Acceptance (c): an altered entry word produces a shim that follows."""

    def shim_of(self, out):
        return out["tee-shim.bin"]

    def test_shim_bytes_and_literal(self):
        p, _ = self.package(9)
        out, report, profile = self.build(p)
        lit = fx.FLASH_BASE + 0x16000 + 0x14 + 1
        self.assertEqual(self.shim_of(out), struct.pack("<4HI", 0x4801, 0x4700, 0x46c0, 0x46c0, lit))
        self.assertEqual(profile["machine_properties"]["ap-entry"], "0x%08x" % lit)
        self.assertEqual(profile["machine_properties"]["boot-pc"], "0x%08x" % (fx.FLASH_BASE + fx.SHIM_OFFSET + 1))
        self.assertEqual(profile["machine_properties"]["ap-code-offset"], "0x16000")
        self.assertEqual(report["entry_stub"]["literal_offset"], 0x64)

    def test_mutated_literal_and_moved_stub_follow(self):
        for lit in (fx.FLASH_BASE + 0x16000 + 0x20 + 1, fx.FLASH_BASE + 0x16000 + 0x2fffb):
            p, _ = self.package(10, literal=lit)
            out, report, _ = self.build(p)
            self.assertEqual(struct.unpack_from("<I", self.shim_of(out), 8)[0], lit)
        # a different register and a different stub position: the shim uses the stub's register
        p, _ = self.package(11, stub_reg=5, stub_off=0x20, lit_off=0x90, literal=fx.FLASH_BASE + 0x16000 + 0x41)
        out, report, _ = self.build(p)
        self.assertEqual(struct.unpack_from("<2H", self.shim_of(out), 0), (0x4800 | 5 << 8 | 1, 0x4700 | 5 << 3))
        self.assertEqual((report["entry_stub"]["stub_offset"], report["entry_stub"]["literal_offset"]), (0x20, 0x90))

    def test_entry_without_a_stub_or_with_two_is_refused(self):
        p, _ = self.package(12, with_stub=False)
        self.refused("E-ENTRY-NOSTUB", p)
        rnd = random.Random(1)
        ap = bytearray(fx.make_ap(rnd))
        fx.thumb_stub(ap, 0x30, 1, 0x70, fx.FLASH_BASE + 0x16001)
        files = fx.make_release(1)
        files["fw_main.bin"] = bytes(ap)
        p, _ = self.package(files=files)
        self.refused("E-ENTRY-AMBIG", p)

    def test_arm_state_literal_and_out_of_range_literal_are_refused(self):
        p, _ = self.package(13, literal=fx.FLASH_BASE + 0x16000 + 0x20)
        self.refused("E-ENTRY-ARM", p)
        p, _ = self.package(14, literal=fx.FLASH_BASE + 0x90001)
        self.refused("E-ENTRY-RANGE", p)


class Overlaps(Base):
    """Acceptance (e): an installer image placed over the shim region is detected."""

    def test_boot_image_over_the_shim_is_detected_and_the_other_slot_is_fine(self):
        p, _ = self.package(15)
        self.build(p)                      # bootb: no overlap
        cfg = fx.base_config()
        cfg["slots"]["fw_boot.bin"] = {"partition": "boota"}
        msg = self.refused("E-OVERLAP", p, cfg)
        self.assertIn("tee-shim", msg)
        self.assertIn("fw_boot.bin", msg)

    def test_shim_must_end_below_the_kernel(self):
        p, _ = self.package(16)
        cfg = fx.base_config()
        cfg["boot"] = dict(cfg["boot"], shim_offset=0x16000 - 4)
        self.refused("E-SHIM-RANGE", p, cfg)

    def test_absolute_ranges_that_overlap_are_refused(self):
        p, files = self.package(17)
        man = fx.manifest_for(files)
        for m in man:
            if m["Name"] == "plug.dll":
                m["BurnAddr"] = "0x%x" % (fx.SIDE_WINDOW_BASE + 0x9000 - 4)    # overlaps the tail of fw_side.bin
        p2, _ = self.package(files=files, manifest=man)
        self.refused("E-OVERLAP", p2)

    def test_address_outside_every_window_is_refused(self):
        p, files = self.package(18)
        man = fx.manifest_for(files)
        man[[m["Name"] for m in man].index("plug.dll")]["BurnAddr"] = "0x78000000"
        p2, _ = self.package(files=files, manifest=man)
        self.refused("E-WINDOW", p2)

    def test_open_question_is_reported_not_decided(self):
        p, _ = self.package(19)
        _, report, _ = self.build(p)
        q = [x for x in report["open_questions"] if x["entry"] == "cfg.json"]
        self.assertEqual(len(q), 1)
        self.assertEqual(q[0]["row"], "core")
        self.assertEqual(q[0]["byte_overlap_with_row_files"], 0)
        self.assertIn("none taken", q[0]["decision"])


class MixedReleases(Base):
    """Acceptance (d): a NAND of another release with this release's AP is refused."""

    def test_nand_image_of_another_release_is_refused(self):
        old, _ = self.package(21)
        new, _ = self.package(22)
        out_old = self.build(old)[0]
        img = self.path("old-nand.img")
        with open(img, "wb") as f:
            f.write(out_old["nand/nand-data.img"])
        msg = self.refused("E-NAND-IMAGE-MISMATCH", new, nand_image=img)
        self.assertIn("different release", msg)
        # the same release's own image is accepted and passed through unchanged
        out_same = self.build(old, nand_image=img)[0]
        self.assertEqual(out_same["nand/nand-data.img"], out_old["nand/nand-data.img"])

    def test_nand_package_of_another_release_is_refused(self):
        new, _ = self.package(22)
        old, _ = self.package(21)
        msg = self.refused("E-MIXED-RELEASE", new, nand_package=P.Package(old))
        self.assertIn("res1.bin", msg)
        same, _ = self.package(22)
        self.build(new, nand_package=P.Package(same))

    def test_nand_image_of_wrong_size_or_not_littlefs(self):
        new, _ = self.package(22)
        junk = self.path("junk.img")
        with open(junk, "wb") as f:
            f.write(b"\xff" * 1000)
        self.refused("E-NAND-IMAGE-MISMATCH", new, nand_image=junk)
        with open(junk, "wb") as f:
            f.write(b"\x00" * (fx.NAND_TOTAL_BLOCKS * fx.BLOCK))
        msg = self.refused("E-NAND-IMAGE-MISMATCH", new, nand_image=junk)
        self.assertIn("no readable file system", msg)


class PositiveControls(Base):
    """Acceptance (f): each bad input is refused with its own message."""

    def test_truncated_entry(self):
        p, files = self.package(31)
        files = dict(files)
        short = dict(files)
        short["fw_audio.bin"] = files["fw_audio.bin"][:-10]
        p2, _ = self.package(files=short, manifest=fx.manifest_for(files))
        msg = self.refused("E-SIZE-SHORT", p2)
        self.assertIn("truncated", msg)
        self.assertIn("fw_audio.bin", msg)

    def test_wrong_md5(self):
        p, files = self.package(31)
        bad = dict(files)
        d = bytearray(bad["fw_audio.bin"])
        d[100] ^= 1
        bad["fw_audio.bin"] = bytes(d)
        p2, _ = self.package(files=bad, manifest=fx.manifest_for(files))
        msg = self.refused("E-MD5", p2)
        self.assertIn("md5", msg)

    def test_ambiguous_partition_table_scan(self):
        p, _ = self.package(32, extra_nor_table=True)
        msg = self.refused("E-TABLE-AMBIGUOUS", p)
        self.assertIn("2 linear partition-table candidates", msg)

    def test_table_that_does_not_fit_the_unit_is_refused(self):
        rows = list(fx.NOR_ROWS)
        rows[-1] = ("tail", 0xf8000, 0x7000)          # chip would end at a size that is not a power of two
        p, _ = self.package(33, nor_rows=rows)
        self.refused("E-TABLE-UNITS", p)

    def test_no_table_at_all(self):
        p, _ = self.package(33, with_tables=False)
        self.refused("E-TABLE-MISSING", p)

    def test_the_three_messages_are_distinct(self):
        msgs = set()
        p, files = self.package(31)
        short = dict(files)
        short["fw_audio.bin"] = files["fw_audio.bin"][:-10]
        msgs.add(self.refused("E-SIZE-SHORT", self.package(files=short, manifest=fx.manifest_for(files))[0]))
        bad = dict(files)
        bad["fw_audio.bin"] = b"\x00" + files["fw_audio.bin"][1:]
        msgs.add(self.refused("E-MD5", self.package(files=bad, manifest=fx.manifest_for(files))[0]))
        msgs.add(self.refused("E-TABLE-AMBIGUOUS", self.package(34, extra_nor_table=True)[0]))
        self.assertEqual(len(msgs), 3)

    def test_longer_entry_and_missing_entry(self):
        p, files = self.package(35)
        longer = dict(files)
        longer["fw_audio.bin"] = files["fw_audio.bin"] + b"\x00"
        self.refused("E-SIZE-LONG", self.package(files=longer, manifest=fx.manifest_for(files))[0])
        files2 = {k: v for k, v in files.items() if k != "plug.dll"}
        self.refused("E-ENTRY-MISSING", self.package(files=files2, manifest=fx.manifest_for(files))[0])

    def test_manifest_problems(self):
        p, files = self.package(36)
        for mutate, code in (
                (lambda m: m[0].update(BurnMode=4), "E-BURNMODE"),
                (lambda m: m[0].update(BurnMode=1, BurnAddr="0x1000"), "E-BURNMODE"),
                (lambda m: m[0].update(Name="../x"), "E-ENTRY-NAME"),
                (lambda m: m[0].update(Name="a/b"), "E-ENTRY-NAME"),
                (lambda m: m.append(dict(m[0])), "E-MANIFEST"),
                (lambda m: m[0].pop("Md5"), "E-MANIFEST"),
                (lambda m: m[0].update(Md5="zz"), "E-MANIFEST"),
                (lambda m: m[[x["Name"] for x in m].index("res1.bin")].update(BurnPath="../up.bin"), "E-ENTRY-NAME"),
                (lambda m: m[[x["Name"] for x in m].index("res1.bin")].update(BurnPath="/abs.bin"), "E-ENTRY-NAME"),
                (lambda m: m[[x["Name"] for x in m].index("res1.bin")].update(BurnPath="sub/res2.bin"), "E-MANIFEST"),
                (lambda m: m[[x["Name"] for x in m].index("plug.dll")].update(BurnAddr="zzz"), "E-ADDR")):
            man = fx.manifest_for(files)
            mutate(man)
            with self.assertRaises(Refusal) as cm:
                P.Package(self.package(files=files, manifest=man)[0])
            self.assertEqual(cm.exception.code, code)

    def test_stamp_refuses_a_non_blank_word_and_unknown_names(self):
        p, _ = self.package(37)
        cfg = fx.base_config(stamp={"value": fx.STAMP, "files": ["fw_boot.bin"]})
        self.refused("E-STAMP", p, cfg)
        cfg = fx.base_config(stamp={"value": fx.STAMP, "files": ["nope.bin"]})
        self.refused("E-CONFIG", p, cfg)

    def test_slot_resolution_refusals(self):
        p, _ = self.package(38)
        cfg = fx.base_config()
        cfg["slots"].pop("fw_boot.bin")          # no row is named by a part of this file name
        self.assertIn("no partition-table row is named", self.refused("E-SLOT-NONE", p, cfg))
        cfg = fx.base_config()
        cfg["slots"]["fw_audio.bin"] = {"partition": "missing-row"}
        self.refused("E-SLOT-NONE", p, cfg)
        cfg = fx.base_config()
        cfg["slots"]["fw_audio.bin"] = {"partition": "core"}      # row of fw_core.bin
        self.refused("E-SLOT-AMBIGUOUS", p, cfg)
        cfg = fx.base_config(auto_slots=False)
        self.refused("E-SLOT-NONE", p, cfg)
        cfg = fx.base_config()
        cfg["slots"]["fw_audio.bin"] = {"partition": "logs"}      # 0x4000 row, file is larger
        self.refused("E-SLOT-FIT", p, cfg)

    def test_auto_slot_refuses_rows_with_siblings(self):
        rows = list(fx.NOR_ROWS)
        rows.insert(len(rows) - 1, ("main_extra", 0xc0000, 0x8000))
        p, _ = self.package(39, nor_rows=rows)
        msg = self.refused("E-SLOT-AMBIGUOUS", p)
        self.assertIn("main_extra", msg)

    def test_config_problems(self):
        p, _ = self.package(40)
        for cfg, code in ((fx.base_config(bogus=1), "E-CONFIG"),
                          (fx.base_config(nand={}), "E-CONFIG"),
                          (fx.base_config(nand={"resource_partition": "nope"}), "E-CONFIG"),
                          (fx.base_config(windows={"nor": {"base": fx.MAIN_WINDOW_BASE}, "side": {"base": fx.SIDE_WINDOW_BASE}}), "E-CONFIG"),
                          (fx.base_config(boot={"shim_offset": 0x1000}), "E-CONFIG"),
                          (fx.base_config(stamp={"value": "zz", "files": ["fw_core.bin"]}), "E-CONFIG")):
            with self.assertRaises(Refusal) as cm:
                self.build(p, cfg)
            self.assertEqual(cm.exception.code, code)

    def test_resource_files_that_do_not_fit_are_refused(self):
        files = fx.make_release(41)
        files["res1.bin"] = random.Random(2).randbytes(40 * fx.BLOCK)
        p, _ = self.package(files=files)
        self.refused("E-NAND-FIT", p)

    def test_file_system_needs_a_partition_name(self):
        p, _ = self.package(42)
        cfg = fx.base_config(nand={})
        self.refused("E-CONFIG", p, cfg)


class NoFirmwareValues(Base):
    def test_report_and_profile_carry_no_home_path(self):
        p, _ = self.package(43)
        out, _, _ = self.build(p)
        for k in ("build-report.json", "image-profile.json", "fw-profile.json"):
            text = out[k].decode()
            self.assertNotIn(os.path.expanduser("~"), text)
            self.assertNotIn(self.tmp, text)

    def test_source_has_no_literals_from_the_package_set(self):
        # no 32-bit constant with the look of a device address in the builder source (flash windows, SRAM, peripherals)
        import re
        root = os.path.join(HERE, "..", "..", "tools", "image", "ota_image")
        bad = []
        for n in sorted(os.listdir(root)):
            if not n.endswith(".py"):
                continue
            with open(os.path.join(root, n)) as f:
                for i, line in enumerate(f, 1):
                    code = line.split("#", 1)[0]
                    for m in re.finditer(r"0x[0-9a-fA-F]{5,}", code):
                        v = int(m.group(0), 16)
                        if v not in (0xffffffff, 0x7fffffff, 0x80000000, 0x3ff, 0x7ff, 0xff87, 0xf800, 0x46c0, 0x00020000, 0x100000, 0xedb88320):
                            bad.append("%s:%d %s" % (n, i, m.group(0)))
        self.assertEqual(bad, [])


class NorImageAndProfile(Base):
    """WS4: the whole-chip image, the derived profile keys, the template and the machine properties."""

    def chip(self):
        return max(s + l for _, s, l in fx.NOR_ROWS)

    def test_whole_chip_image_holds_every_other_image_and_erased_bytes_elsewhere(self):
        p, files = self.package(61)
        out, report, prof = self.build(p)
        full = out["nor-full.bin"]
        nor_bin, nor_low = out["nor.bin"], out["nor-low.bin"]
        kernel = [r for r in fx.NOR_ROWS if r[0] == "main"][0][1]
        self.assertEqual(len(full), prof["nor"]["chip_size"])
        self.assertEqual(full[kernel:kernel + len(nor_bin)], nor_bin)
        self.assertEqual(full[:len(nor_low)], nor_low)
        self.assertEqual(full[fx.SHIM_OFFSET:fx.SHIM_OFFSET + 12], out["tee-shim.bin"])
        accounted = bytearray(len(full))
        accounted[:len(nor_low)] = b"\x01" * len(nor_low)
        accounted[kernel:kernel + len(nor_bin)] = b"\x01" * len(nor_bin)
        accounted[fx.SHIM_OFFSET:fx.SHIM_OFFSET + 12] = b"\x01" * 12
        self.assertTrue(all(b == 0xff for i, b in enumerate(full) if not accounted[i]))
        self.assertEqual(prof["machine_properties"]["nor-image"], "nor-full.bin")
        self.assertEqual(len(full), self.chip())

    def test_whole_chip_image_is_checked_by_verify(self):
        p, _ = self.package(62)
        out, _, _ = self.build(p)
        d = self.path("out-full")
        B.write(out, d)
        pkg = P.Package(p)
        self.assertEqual(__import__("ota_image.verify", fromlist=["x"]).verify(pkg, d), [])
        # a stray byte in erased space: the report's sha256 no longer matches, and the stray byte is named as well
        f = os.path.join(d, "nor-full.bin")
        os.chmod(f, 0o644)
        with open(f, "r+b") as fh:
            fh.seek(self.chip() - 1)
            fh.write(b"\x00")
        problems = __import__("ota_image.verify", fromlist=["x"]).verify(pkg, d)
        self.assertTrue(any("nor-full.bin: sha256 differs" in x for x in problems), problems)
        self.assertTrue(any("first difference at offset 0xfffff (an erased byte was changed)" in x for x in problems), problems)

    def test_whole_chip_image_with_the_shim_inside_the_low_image_span(self):
        # the low image is erased where the shim goes; verify must still accept the whole-chip image
        p, _ = self.package(71)
        cfg = fx.base_config(slots={"fw_audio.bin": {"partition": "audio"}, "fw_boot.bin": {"partition": "boota"},
                                    "fw_side.bin": {"window": "side", "offset": 0}})
        cfg["boot"] = dict(cfg["boot"], shim_offset=0x5000)
        out, _, _ = self.build(p, cfg)
        self.assertGreater(len(out["nor-low.bin"]), 0x5000 + 12)
        self.assertEqual(out["nor-low.bin"][0x5000:0x500c], b"\xff" * 12)
        self.assertEqual(out["nor-full.bin"][0x5000:0x500c], out["tee-shim.bin"])
        d = self.path("out-shim-in-low")
        B.write(out, d)
        self.assertEqual(__import__("ota_image.verify", fromlist=["x"]).verify(P.Package(p), d), [])

    def test_derived_keys_follow_the_table_entry_and_geometry(self):
        p, files = self.package(63)
        out, report, prof = self.build(p)
        got = json.loads(out["fw-profile.json"].decode())
        self.assertEqual(got["nor.chip_size"], self.chip())
        self.assertEqual(got["nor.unit"], fx.NOR_UNIT)
        self.assertEqual(got["nor.image_size"], len(out["nor-full.bin"]))
        self.assertEqual(got["nor.kernel_offset"], [r for r in fx.NOR_ROWS if r[0] == "main"][0][1])
        self.assertEqual(got["nor.shim_offset"], fx.SHIM_OFFSET)
        self.assertEqual(int(got["boot.entry"], 16), prof["boot"]["entry_literal"] and int(prof["boot"]["entry_literal"], 16))
        for name, start, length in fx.NOR_ROWS:
            self.assertEqual(got["nor.part." + name], [start, length])
        self.assertEqual(got["nand.page_size"], fx.NAND_PAGE)
        self.assertEqual(got["nand.block_size"], fx.BLOCK)
        self.assertEqual(got["nand.total_blocks"], fx.NAND_TOTAL_BLOCKS)

    def test_derived_keys_change_with_the_package(self):
        # a different table gives different keys: nothing is a constant of the tool
        rows = [(n, s, l) for n, s, l in fx.NOR_ROWS]
        rows[-1] = ("tail", 0x1f8000, 0x8000)                  # the last row moves, the chip grows to the next power of two
        p, _ = self.package(64, nor_rows=rows)
        out, _, _ = self.build(p)
        got = json.loads(out["fw-profile.json"].decode())
        self.assertEqual(got["nor.part.tail"], [0x1f8000, 0x8000])
        self.assertEqual(got["nor.chip_size"], 0x200000)
        self.assertEqual(len(out["nor-full.bin"]), 0x200000)

    def test_config_keys_win_over_derived_ones(self):
        p, _ = self.package(65)
        out, _, _ = self.build(p, fx.base_config(fw_profile={"nor.unit": 4096}))
        self.assertEqual(json.loads(out["fw-profile.json"].decode())["nor.unit"], 4096)

    def test_template_lists_the_user_keys_not_given_and_marks_them(self):
        p, _ = self.package(66)
        out, _, _ = self.build(p)
        t = json.loads(out["fw-profile.template.json"].decode())
        keys = [k for k, _, _ in PROFILE.USER_KEYS]
        for k in keys:
            self.assertEqual(t[k], "FILL-IN")
            self.assertIn("_note." + k, t)
            self.assertLessEqual(len(t["_note." + k]), 95)
        self.assertIn("NOT A PROFILE", t["_template"])
        self.assertEqual(sorted(k for k in t if not k.startswith("_")), sorted(keys))
        # a key the config already supplies is not asked for again
        out2, _, _ = self.build(p, fx.base_config(fw_profile={"nor.tail_size": "0x1000"}))
        t2 = json.loads(out2["fw-profile.template.json"].decode())
        self.assertNotIn("nor.tail_size", t2)
        self.assertNotIn("_note.nor.tail_size", t2)
        self.assertEqual(json.loads(out2["fw-profile.json"].decode())["nor.tail_size"], "0x1000")
        # no user key leaks into the profile as a marker
        self.assertNotIn("FILL-IN", out["fw-profile.json"].decode())

    def test_user_keys_are_never_derived(self):
        p, _ = self.package(67)
        out, _, _ = self.build(p)
        got = json.loads(out["fw-profile.json"].decode())
        for k, _, _ in PROFILE.USER_KEYS:
            self.assertNotIn(k, got)

    def test_row_names_become_safe_keys_and_the_key_limit_is_kept(self):
        class Nor:
            chip_size, unit = 0x1000000, 512
            rows = [{"name": "Bad Name/1", "offset": 0, "size": 512}, {"name": "bad name/1", "offset": 512, "size": 512},
                    {"name": "x" * 60, "offset": 1024, "size": 512}] + [
                    {"name": "r%02d" % i, "offset": 2048 + 512 * i, "size": 512} for i in range(70)]

        class Nand:
            page, block_size = 2048, 8192

        prof, notes = PROFILE.derive(Nor, Nand, {"total_blocks": 4}, None, 0, None, 1)
        self.assertLessEqual(len(prof), 64)
        self.assertIn("nor.part.bad-name-1", prof)
        self.assertTrue(any("already used" in n for n in notes), notes)
        self.assertTrue(any("longer than" in n for n in notes), notes)
        self.assertTrue(any("do not fit" in n for n in notes), notes)
        self.assertNotIn("boot.entry", prof)                      # no entry stub, no entry key
        merged = PROFILE.merge(prof, {})                         # passes the emulator's rules
        self.assertLessEqual(len(merged), 64)

    def test_cores_give_the_machine_properties_of_the_other_cores(self):
        p, _ = self.package(68)
        cfg = fx.base_config(cores={"cp": {"image": "core.bin", "file": "fw_core.bin"}, "bth": {"image": "side.bin"}})
        out, _, prof = self.build(p, cfg)
        mp = prof["machine_properties"]
        row = [r for r in fx.NOR_ROWS if r[0] == "core"][0]
        self.assertEqual(mp["cp-image"], "core.bin")
        self.assertEqual(int(mp["cp-flash-base"], 16), fx.FLASH_BASE + row[1])
        self.assertEqual(mp["cp-code-offset"], "0x0")
        self.assertEqual(mp["bth-image"], "side.bin")
        line = out["machine-properties.txt"].decode().strip()
        self.assertEqual(dict(kv.split("=", 1) for kv in line.split(",")), mp)
        # naming a file that is not an output, a core without a flash base, a bad key: refused
        for bad in ({"cp": {"image": "nope.bin", "file": "fw_core.bin"}}, {"bth": {"image": "nope.bin"}},
                    {"cp": {"image": "core.bin"}}, {"bth": {"image": "side.bin", "file": "x"}}, {"gpu": {"image": "x"}}):
            with self.assertRaises(Refusal):
                self.build(p, fx.base_config(cores=bad))
        nobase = fx.base_config(cores={"cp": {"image": "core.bin", "file": "fw_core.bin"}})
        nobase["boot"] = {"entry_file": "fw_main.bin"}
        with self.assertRaises(Refusal):
            self.build(p, nobase)

    def test_new_output_names_are_reserved(self):
        p, _ = self.package(69)
        for name in ("nor-full.bin", "fw-profile.template.json", "machine-properties.txt"):
            with self.assertRaises(Refusal):
                self.build(p, fx.base_config(standalone={name: "fw_core.bin"}))

    def test_no_firmware_value_or_home_path_in_the_new_files(self):
        p, _ = self.package(70)
        out, _, _ = self.build(p)
        for k in ("fw-profile.template.json", "machine-properties.txt", "fw-profile.json"):
            text = out[k].decode()
            self.assertNotIn(os.path.expanduser("~"), text)
            self.assertNotIn(self.tmp, text)


def quiet(fn, *a, **k):
    buf, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(err):
        return fn(*a, **k)


class CommandLine(Base):
    def test_build_verify_inspect_and_output_rules(self):
        p, files = self.package(51)
        cfgp = self.path("cfg.json")
        with open(cfgp, "w") as f:
            json.dump(fx.base_config(), f)
        out = self.path("out")
        self.assertEqual(quiet(cli.main, ["build", "--package", p, "--config", cfgp, "--out", out]), 0)
        self.assertEqual(quiet(cli.main, ["verify", "--package", p, "--out", out]), 0)
        self.assertEqual(quiet(cli.main, ["inspect", "--package", p, "--config", cfgp]), 0)
        # the output directory must be new
        self.assertEqual(quiet(cli.main, ["build", "--package", p, "--config", cfgp, "--out", out]), 3)
        self.assertEqual(quiet(cli.main, ["build", "--package", p, "--config", cfgp, "--out", os.path.join(p, "inside")]), 3)
        self.assertFalse(os.path.exists(os.path.join(p, "inside")))
        # images are read-only
        self.assertEqual(os.stat(os.path.join(out, "nor.bin")).st_mode & 0o222, 0)
        # verify notices a changed byte
        os.chmod(os.path.join(out, "nor.bin"), 0o644)
        with open(os.path.join(out, "nor.bin"), "r+b") as f:
            f.seek(0x2000)
            b = f.read(1)
            f.seek(0x2000)
            f.write(bytes([b[0] ^ 1]))
        self.assertEqual(quiet(cli.main, ["verify", "--package", p, "--out", out]), 1)

    def test_refusal_exit_status_and_nothing_written(self):
        p, _ = self.package(52, extra_nor_table=True)
        out = self.path("out2")
        self.assertEqual(quiet(cli.main, ["build", "--package", p, "--out", out]), 3)
        self.assertFalse(os.path.exists(out))


class OutputAndVerifyFailures(Base):
    """check_out compares real paths; write is race-safe and leaves nothing half written; verify reports, never crashes."""

    def test_output_inside_the_package_through_a_symbolic_link_is_refused(self):
        p, _ = self.package(53)
        link = self.path("link")
        os.symlink(p, link)
        for out in (os.path.join(link, "inside"), os.path.join(link, "a", "b")):
            with self.assertRaises(Refusal) as cm:
                B.check_out(out, p)
            self.assertEqual(cm.exception.code, "E-OUT-INSIDE")
        # a link to the package named as the package
        with self.assertRaises(Refusal) as cm:
            B.check_out(os.path.join(p, "x"), link)
        self.assertEqual(cm.exception.code, "E-OUT-INSIDE")
        # a link that already stands at the output name is "exists", even when it dangles
        dangling = self.path("dangling")
        os.symlink(self.path("nowhere"), dangling)
        with self.assertRaises(Refusal) as cm:
            B.check_out(dangling, p)
        self.assertEqual(cm.exception.code, "E-OUT-EXISTS")
        B.check_out(self.path("fresh"), p)          # an ordinary new folder is accepted

    def test_output_inside_the_tool_tree_is_refused(self):
        tree = B._tool_tree()
        self.assertTrue(tree, "the test runs from the source tree")
        p, _ = self.package(54)
        with self.assertRaises(Refusal) as cm:
            B.check_out(os.path.join(tree, "tests", "never-created-output"), p)
        self.assertEqual(cm.exception.code, "E-OUT-INSIDE")

    def test_folder_that_appears_before_write_is_out_exists_and_untouched(self):
        d = self.path("raced")
        os.mkdir(d)
        with open(os.path.join(d, "keep"), "wb") as f:
            f.write(b"k")
        with self.assertRaises(Refusal) as cm:
            B.write({"a": b"1"}, d)
        self.assertEqual(cm.exception.code, "E-OUT-EXISTS")
        self.assertEqual(os.listdir(d), ["keep"])

    def test_write_failure_removes_the_half_written_folder(self):
        d = self.path("half")
        with self.assertRaises(Refusal) as cm:
            B.write({"a": b"1", "a/b": b"2"}, d)           # "a" is a file when "a/b" needs a folder
        self.assertEqual(cm.exception.code, "E-OUT-WRITE")
        self.assertFalse(os.path.exists(d))

    def test_verify_reports_a_truncated_image_and_a_missing_report_as_messages(self):
        from ota_image import verify as V
        p, _ = self.package(55)
        out, _, _ = self.build(p)
        d = self.path("out-v")
        B.write(out, d)
        pkg = P.Package(p)
        self.assertEqual(V.verify(pkg, d), [])
        f = os.path.join(d, "nor.bin")
        os.chmod(f, 0o644)
        with open(f, "r+b") as fh:
            fh.truncate(100)
        problems = V.verify(pkg, d)
        self.assertTrue(any(x.startswith("E-IMAGE-TRUNCATED: nor.bin is 100 bytes") for x in problems), problems)
        os.remove(f)
        problems = V.verify(pkg, d)
        self.assertTrue(any(x.startswith("E-IMAGE-MISSING: nor.bin") for x in problems), problems)
        # no report, an empty folder, a report that is not JSON, a report without the fields
        empty = self.path("empty")
        os.mkdir(empty)
        for case in ("none", "text", "fields"):
            e = self.path("rep-" + case)
            os.mkdir(e)
            if case == "text":
                with open(os.path.join(e, "build-report.json"), "w") as fh:
                    fh.write("{not json")
            if case == "fields":
                with open(os.path.join(e, "build-report.json"), "w") as fh:
                    fh.write("{}")
            with self.assertRaises(Refusal) as cm:
                V.verify(pkg, e)
            self.assertEqual(cm.exception.code, "E-VERIFY-REPORT", case)
        self.assertEqual(quiet(cli.main, ["verify", "--package", p, "--out", empty]), 3)

    def test_the_profile_check_enforces_the_emulators_limits(self):
        good = [{"a.b": 1}, {"k": "0x10"}, {"k": [1, "0x20", "7"]}, {"k": "FILL-IN"}, {"k" * 47: 1}, {"k": "x" * 95}, {"k": 2 ** 64 - 1}]
        for g in good:
            C._check_profile(g)
        bad = [{"k": 2 ** 64}, {"k": [1, "abc"]}, {"k": ["FILL-IN"]}, {"k" * 48: 1}, {"k": "x" * 96}, {"k": [2 ** 64]}, {"k": ["0x1" + "0" * 16]},
               {"k": list(range(17))}, {"": 1}]
        for b in bad:
            with self.assertRaises(Refusal, msg=repr(b)[:60]):
                C._check_profile(b)


if __name__ == "__main__":
    unittest.main()
