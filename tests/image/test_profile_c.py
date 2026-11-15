# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""The profile files the builder writes are read with the emulator's own parser (compiled from the tree).

Skipped only when no C compiler exists at all; a compiler that cannot build the check program is a failure.
Synthetic packages only.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "image"))
import fixtures as fx  # noqa: E402
from ota_image import build as B, config as C, package as P, profile as PROFILE  # noqa: E402
from ota_image.errors import Refusal  # noqa: E402

OURS = os.path.abspath(os.path.join(HERE, "..", "ours"))
HDR = os.path.abspath(os.path.join(HERE, "..", "..", "hw", "arm"))


class BuilderOutputIsAcceptedByTheEmulatorsParser(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        cls.tmp = tempfile.mkdtemp(prefix="otaimg-c-")
        cls.exe = None
        cls.compile_error = None
        if cls.cc:
            exe = os.path.join(cls.tmp, "check")
            r = subprocess.run([cls.cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I" + HDR, os.path.join(OURS, "fwprofile_check.c"), "-o", exe],
                               capture_output=True, text=True)
            if r.returncode == 0:
                cls.exe = exe
            else:
                cls.compile_error = (r.stdout + r.stderr).strip()[-2000:]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def need_exe(self):
        if not self.cc:
            self.skipTest("no C compiler for the check program")
        if not self.exe:
            self.fail("the C check program does not compile with %s:\n%s" % (self.cc, self.compile_error))

    def run_check(self, name, data):
        p = os.path.join(self.tmp, name)
        with open(p, "wb") as f:
            f.write(data)
        return subprocess.run([self.exe, p], capture_output=True, text=True).stdout.strip()

    def test_profile_and_template(self):
        self.need_exe()
        d = os.path.join(self.tmp, "pkg")
        fx.write_package(d, fx.make_release(81))
        out, _, _ = B.plan(P.Package(d), C.Config(fx.base_config()))
        prof = self.run_check("fw-profile.json", out["fw-profile.json"])
        self.assertTrue(prof.startswith("ok keys="), prof)
        self.assertIn("placeholders=0", prof)
        tpl = self.run_check("fw-profile.template.json", out["fw-profile.template.json"])
        self.assertTrue(tpl.startswith("ok keys="), tpl)
        self.assertIn("placeholders=%d" % len(PROFILE.USER_KEYS), tpl)
        for key, _, _ in PROFILE.USER_KEYS:
            self.assertIn(key, tpl)

    def test_the_check_program_does_refuse(self):
        self.need_exe()
        self.assertTrue(self.run_check("bad.json", b'{"a": -1}').startswith("error:"))

    def test_the_builders_profile_check_agrees_with_the_emulators_parser(self):
        self.need_exe()
        cases = [
            b'{"a": 1}', b'{"a": 18446744073709551615}', b'{"a": 18446744073709551616}', b'{"a": "0x10"}', b'{"a": "FILL-IN"}',
            b'{"a": [1, "0x20", "7"]}', b'{"a": [1, "abc"]}', b'{"a": ["FILL-IN"]}', b'{"a": ["0x10000000000000000"]}',
            b'{"a": -1}', b'{"a": 1.5}', b'{"a": true}', b'{"a": {"b": 1}}', b'{"A": 1}', b'{"a b": 1}', b'{"": 1}',
            b'{"' + b"k" * 47 + b'": 1}', b'{"' + b"k" * 48 + b'": 1}', b'{"a": "' + b"x" * 95 + b'"}', b'{"a": "' + b"x" * 96 + b'"}',
            b'{"a": [' + b",".join(b"%d" % i for i in range(16)) + b']}', b'{"a": [' + b",".join(b"%d" % i for i in range(17)) + b']}',
            b'{"a": "x\\\\y"}', b'{"a": []}',
        ]
        for i, raw in enumerate(cases):
            c_ok = self.run_check("case%d.json" % i, raw).startswith("ok")
            try:
                C._check_profile(json.loads(raw.decode()))
                py_ok = True
            except Refusal:
                py_ok = False
            self.assertEqual(py_ok, c_ok, "case %r: builder accepts=%s, emulator accepts=%s" % (raw[:70], py_ok, c_ok))


if __name__ == "__main__":
    unittest.main()
