# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only diagnostics of the machine, qtest only: the PC sampler's pointer
and field (OURS_PC_SAMPLE with OURS_PC_SAMPLE_CUR) and the GPU fade capture
(OURS_GPU_FADE_DIR, OURS_GPU_FADE_LOG).

EMU-ONLY. No firmware, no device.  Run with the built emulator, from the
top of the tree:
    MIBAND_BEST1700_QEMU=<path to qemu-system-arm> \\
        python3 tests/ours/test_best1700_diag_qtest.py -v

Each test starts its own QEMU process (qtest accelerator, synthetic image,
the Machine helper of test_best1700_chip_reset_qtest.py).  Every address and
value here is synthetic, or a base address or register of the public machine
model (the GPU base is read from the machine's sources under hw/arm).

What is checked:
  * PC sampler (installed when the second core boots its own image, so these
    machines get a synthetic one): with an address, each sample prints the
    32-bit word there as cur=; with a field offset and size, also that many
    bytes at cur + offset
    as field= (none when the word is 0, and none, without a read, when the
    word points at a device's registers); without OURS_PC_SAMPLE_CUR no cur=
    is printed; a malformed value is refused at start, also on a machine
    without the sampler;
  * GPU fade capture: a synthetic command stream whose only draw is a faded
    paint-mode 0xa101 rectangle is captured to cap-000 with the draw's own
    target (taken from the GPU states) before and after, its source, the
    states and meta.txt; the blend changes the target inside the rectangle
    only; a full-alpha draw and a stream with two draws are not captured;
    OURS_GPU_FADE_LOG writes one ours-fadelog line per 0xa101 draw; with
    MIBAND_GPU_VERIFY=1 (every draw drawn twice) a draw is still noted once.
"""

import glob
import os
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_best1700_chip_reset_qtest import Machine, EXE  # noqa: E402

PTR = 0x26b31000           # synthetic RAM word that holds a pointer
TASK = 0x26b32000          # synthetic pointer value (a RAM address)
FIELD_OFF = 0x10           # synthetic field offset

TOP = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def machine_constant(name):
    """A #define of the public machine model, read from the sources under hw/arm of this tree."""
    for path in sorted(glob.glob(os.path.join(TOP, "hw", "arm", "*.c"))):
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                w = line.split()
                if len(w) >= 3 and w[0] == "#define" and w[1] == name:
                    return int(w[2].rstrip("uU"), 16)
    raise LookupError(name)


GPU = machine_constant("BEST1700_GPU_BASE")
FB = 0x26b33000            # synthetic target buffer in RAM: 32 x 16 pixels, 2 bytes each, stride 64
SRC = 0x26b34000           # synthetic source in RAM: 8 x 8 coverage bytes
STREAM = 0x26b35000        # synthetic command stream in RAM
TW, TH, TSTRIDE = 32, 16, 64
WHITE = (1 << 24) - 1      # pen colour bits


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def pen(alpha):
    return (alpha << 24) | WHITE


@unittest.skipUnless(EXE, "MIBAND_BEST1700_QEMU is not set")
class PcSampleQtest(unittest.TestCase):
    def start(self, env):
        m = Machine(EXE, env, bth=True)   # the sampler is installed only when the second core boots its own image
        self.addCleanup(m.close)
        return m

    def samples(self, m, want):
        m.step(5_000_000)
        deadline = time.monotonic() + 5
        while True:
            lines = [l for l in m.log().splitlines() if l.startswith("pcsamp:")]
            if len(lines) >= want:
                return lines
            self.assertLess(time.monotonic(), deadline, m.log())
            time.sleep(0.01)

    def test_pointer_and_field(self):
        m = self.start({"OURS_PC_SAMPLE": "0:1:3:1", "OURS_PC_SAMPLE_CUR": "%x:%x:2" % (PTR, FIELD_OFF)})
        m.w32(PTR, TASK)
        m.w32(TASK + FIELD_OFF, 0xabcd1234)
        lines = self.samples(m, 3)
        self.assertEqual(len(lines), 3, lines)
        for t, line in zip((1, 2, 3), lines):
            self.assertTrue(line.startswith("pcsamp: t=%dms core=0 " % t), line)
            self.assertIn(" cur=%08x field=0x1234 exc=" % TASK, line)
            print("    stderr:", line)

    def test_word_field_and_zero_pointer(self):
        m = self.start({"OURS_PC_SAMPLE": "0:1:2:1", "OURS_PC_SAMPLE_CUR": "%x:%x" % (PTR, FIELD_OFF)})
        m.w32(TASK + FIELD_OFF, 0xabcd1234)
        m.step(1_250_000)          # first sample at 1 ms: the pointer word is still 0
        m.w32(PTR, TASK)
        lines = self.samples(m, 2)
        self.assertIn(" cur=00000000 field=none exc=", lines[0])
        self.assertIn(" cur=%08x field=0xabcd1234 exc=" % TASK, lines[1])

    def test_address_only_and_unset(self):
        m = self.start({"OURS_PC_SAMPLE": "0:1:1:1", "OURS_PC_SAMPLE_CUR": "%x" % PTR})
        m.w32(PTR, TASK)
        line = self.samples(m, 1)[0]
        self.assertIn(" cur=%08x exc=" % TASK, line)
        self.assertNotIn("field=", line)
        m2 = self.start({"OURS_PC_SAMPLE": "0:1:1:1"})
        line = self.samples(m2, 1)[0]
        self.assertNotIn("cur=", line)

    def test_field_behind_a_device_pointer_is_not_read(self):
        # the pointer word holds the base of the GPU's registers: the field there is not read (no read side effects)
        m = self.start({"OURS_PC_SAMPLE": "0:1:1:1", "OURS_PC_SAMPLE_CUR": "%x:%x" % (PTR, FIELD_OFF)})
        m.w32(PTR, GPU)
        line = self.samples(m, 1)[0]
        self.assertIn(" cur=%08x field=none exc=" % GPU, line)

    def test_malformed_value_is_refused_without_the_sampler(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        env["OURS_PC_SAMPLE_CUR"] = "xyz"
        with tempfile.TemporaryDirectory() as d:
            img = Path(d) / "a.bin"
            img.write_bytes(bytes(64))
            r = subprocess.run([EXE, "-M", "miband-best1700", "-kernel", str(img), "-display", "none", "-monitor", "none",
                                "-accel", "qtest", "-qtest", "null", "-nic", "none"],
                               env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("OURS_PC_SAMPLE_CUR must be", r.stderr)

    def test_malformed_values_are_refused(self):
        for bad in ("xyz", "%x:" % PTR, "%x:10:3" % PTR, "%x:10:2:1" % PTR, "1%08x" % PTR, "-1",
                    "%x:-4" % PTR, "%x:1%08x" % (PTR, FIELD_OFF), "%x:10:" % PTR, " %x" % PTR):
            env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
            env.update({"OURS_PC_SAMPLE": "0:1:1:1", "OURS_PC_SAMPLE_CUR": bad})
            with tempfile.TemporaryDirectory() as d:
                img = Path(d) / "a.bin"
                img.write_bytes(bytes(64))
                bth = Path(d) / "b.bin"
                bth.write_bytes(b"\xfe\xe7" * 64)
                r = subprocess.run([EXE, "-M", "miband-best1700,bth-real-boot=on,bth-image=" + str(bth), "-kernel", str(img),
                                    "-display", "none", "-monitor", "none",
                                    "-accel", "qtest", "-qtest", "null", "-nic", "none"],
                                   env=env, capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 1, bad + "\n" + r.stderr)
            self.assertIn("OURS_PC_SAMPLE_CUR must be", r.stderr, bad)


def gpu_stream(pen_value, draws=1):
    """A command stream of the GPU model: one state write per register (opcode 3), draws rectangles (opcode 4, one unit)
    and an end (opcode 0).  The values are synthetic; the encodings are those of hw/arm/miband_gpu.c."""
    one = f32(1.0)
    eighth = f32(0.125)                       # texel step for an 8-pixel source
    states = {0xa00: 0x0000a101, 0xa02: pen_value, 0xa10: 0x101, 0xa11: FB, 0xa12: TSTRIDE, 0xa13: (TH << 16) | TW,
              0xa18: 0, 0xa19: 0, 0xa1a: one, 0xa1c: eighth, 0xa1d: 0, 0xa1e: 0, 0xa20: 0, 0xa21: eighth, 0xa22: 0,
              0xa25: 0x01000102, 0xa27: 0, 0xa29: SRC, 0xa2b: 8, 0xa2f: (8 << 16) | 8, 0xad1: 0}
    out = b""
    for reg, val in states.items():
        out += struct.pack("<II", (3 << 28) | (1 << 16) | reg, val)
    for k in range(draws):
        out += struct.pack("<IIHHHH", (4 << 28) | 1, 0, 2 + 10 * k, 2, 8, 8)
    out += struct.pack("<II", 0, 0)
    return out


@unittest.skipUnless(EXE, "MIBAND_BEST1700_QEMU is not set")
class GpuFadeQtest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory(prefix="fade-qtest-")
        self.addCleanup(self.dir.cleanup)

    def start(self, env):
        m = Machine(EXE, env)
        self.addCleanup(m.close)
        return m

    def write(self, m, addr, data):
        m.command(f"write {addr:#x} {len(data)} 0x{data.hex()}")

    def submit(self, m, pen_value, draws=1):
        target = bytes((i * 7) & 0xff for i in range(TSTRIDE * TH))
        self.write(m, FB, target)
        self.write(m, SRC, b"\xff" * 64)
        stream = gpu_stream(pen_value, draws)
        self.write(m, STREAM, stream)
        m.w32(GPU + 0x500, STREAM)
        m.w32(GPU + 0x504, len(stream) // 8)
        return target

    def test_faded_draw_is_captured_from_the_gpu_state(self):
        m = self.start({"OURS_GPU_FADE_DIR": self.dir.name})
        target = self.submit(m, pen(0x80))
        cap = Path(self.dir.name) / "cap-000"
        self.assertTrue(cap.is_dir(), m.log())
        before = (cap / "target-before.bin").read_bytes()
        after = (cap / "target-after.bin").read_bytes()
        self.assertEqual(before, target, "target before the draw")
        self.assertEqual(after, m.read(FB, TSTRIDE * TH), "target after the submission")
        self.assertEqual((cap / "source.bin").read_bytes(), b"\xff" * 64)
        states = (cap / "states-le.bin").read_bytes()
        self.assertEqual(len(states), 0x4000)
        self.assertEqual(struct.unpack_from("<I", states, 0xa02 * 4)[0], pen(0x80))
        self.assertEqual(struct.unpack_from("<I", states, 0xa11 * 4)[0], FB)
        meta = (cap / "meta.txt").read_text()
        self.assertIn("stream_addr=%08x " % STREAM, meta)
        self.assertIn("target_addr=%08x target_stride=%d target_height=%d target_bytes=%d " % (FB, TSTRIDE, TH, TSTRIDE * TH), meta)
        self.assertIn(" mode=0000a101 a02=%08x a25=01000102 " % pen(0x80), meta)
        changed = [i for i in range(len(before)) if before[i] != after[i]]
        self.assertTrue(changed, "the faded draw painted")
        for i in changed:          # only inside the rectangle x 2..9, y 2..9
            y, x = divmod(i, TSTRIDE)
            self.assertTrue(2 <= y < 10 and 4 <= x < 20, (i, x, y))
        self.assertFalse((Path(self.dir.name) / "cap-001").exists())

    def test_full_alpha_and_two_draws_are_not_captured(self):
        m = self.start({"OURS_GPU_FADE_DIR": self.dir.name})
        self.submit(m, pen(0xff))
        self.submit(m, pen(0x80), draws=2)
        m.r32(GPU + 0x500)
        self.assertEqual(list(Path(self.dir.name).iterdir()), [], m.log())
        self.submit(m, pen(0x40))
        self.assertTrue((Path(self.dir.name) / "cap-000").is_dir(), "the next single faded draw is captured")

    def test_fade_log(self):
        m = Machine(EXE, {"OURS_GPU_FADE_LOG": "1"}, extra_args=["-d", "unimp", "-D", str(Path(self.dir.name) / "q.log")])
        self.addCleanup(m.close)
        self.submit(m, pen(0x33), draws=2)
        m.r32(GPU + 0x500)
        log = (Path(self.dir.name) / "q.log").read_text(errors="replace")
        lines = [l for l in log.splitlines() if l.startswith("ours-fadelog ")]
        self.assertEqual(len(lines), 2, log[-2000:])
        self.assertIn(" a25=01000102 pen=%08x" % pen(0x33), lines[0])

    def test_verify_mode_notes_each_draw_once(self):
        # MIBAND_GPU_VERIFY=1 draws every draw twice; the capture and the fade log still see one draw
        m = Machine(EXE, {"OURS_GPU_FADE_DIR": self.dir.name, "OURS_GPU_FADE_LOG": "1", "MIBAND_GPU_VERIFY": "1"},
                    extra_args=["-d", "unimp", "-D", str(Path(self.dir.name) / "q.log")])
        self.addCleanup(m.close)
        target = self.submit(m, pen(0x80))
        cap = Path(self.dir.name) / "cap-000"
        self.assertTrue(cap.is_dir(), m.log())
        self.assertEqual((cap / "target-before.bin").read_bytes(), target)
        self.assertEqual((cap / "target-after.bin").read_bytes(), m.read(FB, TSTRIDE * TH))
        log = (Path(self.dir.name) / "q.log").read_text(errors="replace")
        self.assertEqual(len([l for l in log.splitlines() if l.startswith("ours-fadelog ")]), 1, log[-2000:])


if __name__ == "__main__":
    unittest.main()
