# SPDX-License-Identifier: GPL-2.0-or-later
"""The GPU detectors OURS_GPUDET_JUNK (H92) and OURS_GPUDET_STALE (H93), qtest and short TCG runs: each flag kind fires
on a constructed positive and stays silent on the matching negative; with no switch set nothing is installed and guest
memory is untouched; unsafe setups are refused.

EMU-ONLY. No firmware, no device. Run with the built emulator, from the top of the tree:
    MIBAND_BEST1700_QEMU=<path to qemu-system-arm> python3 tests/ours/test_gpu_detect_qtest.py -v

The GPU state is synthetic: one A8 rectangle blit (12x16 source, stride 12, point sampling, source-over blend) onto a
2-byte-per-pixel target, with the source matrix computed from the rectangle. All addresses are test windows. The cache
maintenance writes are made by guest code (a short Thumb program assembled with clang) on core 0, the AP.
"""

import os
import struct
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_best1700_chip_reset_qtest import Machine, IMAGE_HEAD  # noqa: E402
import glob  # noqa: E402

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
PSRAM = 0x18 << 24          # PSRAM, cacheable view of the machine model
NC = 0x20 << 24             # offset of the non-cacheable view of the same RAM
CMDBUF_ADDRESS, CMDBUF_SIZE = 0x500, 0x504
DCIMVAC, DCCMVAC = 0xE000EF5C, 0xE000EF68



def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


RECT = (100, 20, 12, 16)                     # target rectangle x, y, w, h
SRC_W, SRC_H, SRC_STRIDE = 12, 16, 12        # A8 source
TGT_STRIDE, TGT_W, TGT_H = 0x400, 256, 64    # 2 bytes per pixel


def matrix(rect, sw, sh, scale=1):
    """source matrix of the model: u = (c0 + x0*x) * sw, v = (c1 + y1*y) * sh; texel centres, scale = upscale factor"""
    x, y = rect[0], rect[1]
    return {0xa18: f32(-x / (scale * sw) + 0.5 / (scale * sw)), 0xa1c: f32(1 / (scale * sw)),
            0xa19: f32(-y / (scale * sh) + 0.5 / (scale * sh)), 0xa21: f32(1 / (scale * sh))}


# one rectangle blit: mode (source-over), pen, target format/stride/size, the constant parts of the matrix, source
# format (A8, point), source stride and size; addresses (0xa11, 0xa29) are set per test.
BLIT = {0xa00: 0xa101, 0xa02: 0xff20c040, 0xa10: 0x101, 0xa12: TGT_STRIDE, 0xa13: TGT_H << 16 | TGT_W,
        0xa1a: f32(1.0), 0xa1d: 0, 0xa1e: 0, 0xa20: 0, 0xa22: 0, 0xa25: 0x1000102, 0xa27: 0,
        0xa2b: SRC_STRIDE, 0xa2d: 0, 0xa2f: SRC_H << 16 | SRC_W, **matrix(RECT, SRC_W, SRC_H)}

CMD = PSRAM + NC + (4 << 20)        # command buffer (non-cacheable alias)
JUNK_WIN = PSRAM + NC + (1 << 20)   # junk test window = the source
STALE_WIN = PSRAM + (3 << 20)       # stale test window, cacheable alias
STALE_SRC = STALE_WIN       # CPU view of the source; GPU reads it through + NC
STALE_TGT = STALE_WIN       # target tests only: rows 20..35 at stride 0x400 fall inside the 64 KiB window
PLAIN_SRC = PSRAM + NC + (24 << 16) # an all-0xff source outside every window
PLAIN_TGT = PSRAM + NC + (2 << 20)  # a target outside every window
TGT_BYTES = TGT_STRIDE * TGT_H

# 2x upscale of the same source (point sampling repeats every texel twice in x and y): matrix and rectangle
SRECT = (100, 20, 2 * SRC_W, 2 * SRC_H)
SCALED = matrix(SRECT, SRC_W, SRC_H, 2)


def stream(src, tgt, rect=RECT, extra=None):
    s = dict(BLIT)
    s.update(extra or {})
    s[0xa29] = src
    s[0xa11] = tgt
    out = b""
    for reg, val in sorted(s.items()):
        out += struct.pack("<II", (3 << 28) | (1 << 16) | reg, val)
    out += struct.pack("<II", (4 << 28) | 1, 0) + struct.pack("<4H", *rect)
    out += struct.pack("<II", 0, 0)
    return out


def noise(address):
    """the detector's fill byte for a guest address (miband_gpu_detect.c noise(), 32-bit arithmetic)"""
    m = (1 << 32) - 1
    h = (address * 2654435761) & m
    h ^= h >> 15
    h = (h * 2246822507) & m
    b = h >> 24
    return 90 if b == 0 else 165 if b == 255 else b      # never 0x00 or 0xff


class Det(Machine):
    """Machine with -d guest_errors (the detectors' flag lines are LOG_GUEST_ERROR); otherwise Machine's start."""
    def __init__(self, exe, env_extra):
        import queue, subprocess, tempfile, threading
        self.temp = tempfile.TemporaryDirectory(prefix="gpudet-qtest-")
        d = Path(self.temp.name)
        self.stderr_path = d / "qemu.stderr"
        self.stderr = self.stderr_path.open("wb")
        image = d / "synthetic-ap.bin"
        image.write_bytes(IMAGE_HEAD + b"\xfe\xe7" + bytes(0x1000))
        env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        env.update(env_extra)
        self.qmp_path = str(d / "qmp.sock")
        cmd = [exe, "-M", "miband-best1700", "-kernel", str(image), "-display", "none", "-monitor", "none",
               "-accel", "qtest", "-qtest", "stdio", "-serial", "null", "-nic", "none", "-d", "guest_errors",
               "-qmp", f"unix:{self.qmp_path},server=on,wait=off"]
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr,
                                        text=True, bufsize=1, env=env)
        self.lines = queue.Queue()
        threading.Thread(target=self._reader, daemon=True).start()

    def write(self, a, data):
        self.command(f"write {a:#x} {len(data)} 0x{data.hex()}")

    def submit(self, src, tgt, rect=RECT, extra=None):
        s = stream(src, tgt, rect, extra)
        self.write(CMD, s)
        self.w32(GPU + CMDBUF_ADDRESS, CMD)
        self.w32(GPU + CMDBUF_SIZE, len(s) // 8)
        self.step(1000)


def thumb_program(ops):
    """Assemble a straight-line Thumb program (Apple/LLVM clang, thumbv8.1m.main) from ops:
    ("w32", addr, value) store a word; ("copy", dst, src, nbytes) word copy; then 'b .'. Returns the raw .text bytes."""
    import subprocess, tempfile
    asm = [".syntax unified", ".thumb", ".text", ".global _start", "_start:"]
    for i, op in enumerate(ops):
        if op[0] == "w32":
            asm += [f"ldr r0, ={op[1]:#x}", f"ldr r1, ={op[2]:#x}", "str r1, [r0]", "dsb"]
        elif op[0] == "copy":
            asm += [f"ldr r0, ={op[1]:#x}", f"ldr r1, ={op[2]:#x}", f"ldr r2, ={(op[3] + 3) // 4:#x}",
                    f"1{i}:", "ldr r3, [r1], #4", "str r3, [r0], #4", "subs r2, r2, #1", f"bne 1{i}b", "dsb"]
    asm += ["9: b 9b", ".ltorg"]
    with tempfile.TemporaryDirectory() as t:
        src, obj = Path(t) / "p.s", Path(t) / "p.o"
        src.write_text("\n".join(asm) + "\n")
        subprocess.run(["clang", "--target=thumbv8.1m.main-none-eabi", "-x", "assembler", "-c", str(src), "-o", str(obj)],
                       check=True)
        e = obj.read_bytes()
    shoff, = struct.unpack_from("<I", e, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", e, 0x2e)
    sh = [struct.unpack_from("<10I", e, shoff + i * shentsize) for i in range(shnum)]
    names = sh[shstrndx]
    for h in sh:
        n = e[names[4] + h[0]:e.index(b"\0", names[4] + h[0])]
        if n == b".text":
            return e[h[4]:h[4] + h[5]]
    raise RuntimeError("no .text")


def run_program(exe, env_extra, ops, blobs, seconds=3.0, timing=("-icount", "shift=3,align=off,sleep=off"), rc=None):
    """TCG run of a synthetic AP image whose code is ops (default AP entry = image start); blobs = {addr: bytes}
    loaded by -device loader. Stopped by SIGTERM after `seconds` (normal exit, so the detector summary is printed).
    Returns stderr."""
    import subprocess, tempfile
    with tempfile.TemporaryDirectory(prefix="gpudet-tcg-") as t:
        d = Path(t)
        img = d / "ap.bin"
        img.write_bytes(thumb_program(ops))          # the machine's default AP entry is the image start (+1, Thumb)
        args = [exe, "-M", "miband-best1700", "-kernel", str(img), "-display", "none", "-monitor", "none",
                "-serial", "null", "-nic", "none", "-d", "guest_errors", *timing]
        for i, (a, data) in enumerate(sorted(blobs.items())):
            f = d / f"blob{i}.bin"
            f.write_bytes(data)
            args += ["-device", f"loader,file={f},addr={a:#x},force-raw=on"]
        env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        env.update(env_extra)
        errp = d / "stderr"
        with errp.open("wb") as err:
            p = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=err, env=env)
            try:
                p.wait(timeout=seconds)            # a refused start exits by itself
            except subprocess.TimeoutExpired:
                p.terminate()
                p.wait(timeout=10)
        if rc is not None:
            rc.append(p.returncode)
        return errp.read_text(errors="replace")


EXE = os.environ.get("MIBAND_BEST1700_QEMU")
GLYPH = bytes((i * 37 + 11) % 254 + 1 for i in range(SRC_W * SRC_H))   # nonzero, not 0xff


@unittest.skipUnless(EXE, "MIBAND_BEST1700_QEMU is not set")
class GpuDetectQtest(unittest.TestCase):
    def start(self, env):
        env = dict(env)
        m = Det(EXE, env)
        self.addCleanup(m.close)
        return m

    def finish(self, m):
        """stop qemu (SIGTERM -> normal exit -> atexit summary) and return the whole stderr"""
        m.process.terminate()
        m.process.wait(timeout=10)
        return m.log()

    def flags(self, text, kind):
        return [l for l in text.splitlines() if l.startswith("gpu-detect guest error: " + kind + " ")]

    # ---- default off ----
    def test_off_nothing_installed(self):
        m = self.start({})
        m.write(JUNK_WIN, GLYPH[:SRC_W * 10])
        m.write(PLAIN_TGT, bytes(64))
        m.submit(JUNK_WIN, PLAIN_TGT)
        m.submit(JUNK_WIN, PLAIN_TGT)
        self.assertEqual(m.read(JUNK_WIN, SRC_W * 10), GLYPH[:SRC_W * 10], "no switch: the window is not filled")
        self.assertEqual(m.read(JUNK_WIN + SRC_W * 10, 16), bytes(16))
        log = self.finish(m)        # cache-op writes from guest code with no switch: test_off_program_silent
        self.assertNotIn("gpu-detect", log)

    # ---- junk ----
    def test_junk_fill_only_inside_window(self):
        # noise fills exactly the 32 KiB window: its first and last bytes are noise, the bytes after it stay zero
        # (the RAM starts zeroed, qtest runs no guest code, and noise() never returns 0x00)
        m = self.start({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000"})
        m.write(PLAIN_TGT, bytes(64))
        m.submit(JUNK_WIN, PLAIN_TGT)
        first, last = m.read(JUNK_WIN, 64), m.read(JUNK_WIN + 0x8000 - 64, 64)
        past = m.read(JUNK_WIN + 0x8000, 64)
        self.finish(m)
        self.assertEqual(first, bytes(noise(JUNK_WIN + i) for i in range(64)))
        self.assertEqual(last, bytes(noise(JUNK_WIN + 0x8000 - 64 + i) for i in range(64)))
        self.assertEqual(past, bytes(64), "nothing past the window end is written")

    def junk_run(self, rows_written, rect=RECT, extra=None):
        m = self.start({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000"})
        m.write(PLAIN_TGT, bytes(64))
        m.submit(JUNK_WIN, PLAIN_TGT)                    # first submit resolves the window and leaves noise
        m.write(JUNK_WIN, GLYPH[:SRC_W * rows_written])  # the guest's copy: rows_written rows of the glyph
        m.submit(JUNK_WIN, PLAIN_TGT, rect, extra)
        after = m.read(JUNK_WIN, SRC_W * SRC_H)
        return self.finish(m), after

    def test_junk_positive_short_copy(self):
        log, after = self.junk_run(10)
        f = self.flags(log, "junk")
        self.assertTrue(f, "junk must fire when 6 of 16 rows were not written\n" + log)
        self.assertIn("y=10", f[0])
        self.assertIn("x=7 ", f[0], "the 8th noise texel of row 10 (x 0..7), not a pre-sample read")
        self.assertIn("flags junk=", log)
        # after the second submit the fill has rewritten the whole window with the address-keyed noise
        self.assertEqual(after, bytes(noise(JUNK_WIN + i) for i in range(len(after))), "noise was applied")

    def test_junk_negative_full_copy(self):
        log, _ = self.junk_run(SRC_H)
        self.assertFalse(self.flags(log, "junk"), log)
        self.assertIn("flags junk=0", log)

    def test_junk_positive_scaled(self):
        # 2x upscale: each texel is read twice in a row and every source row twice; a per-row x+1 counter never passes 1
        log, _ = self.junk_run(10, SRECT, SCALED)
        f = self.flags(log, "junk")
        self.assertTrue(f, "junk must fire on an upscaled blit of a short copy\n" + log)
        self.assertIn("y=10", f[0])

    def test_junk_flash_window_not_written(self):
        # a window in the flash (read-only memory) must never resolve, so the noise fill never writes the flash
        flash = machine_constant("BEST1700_AP_BASE") + (1 << 20)
        m = self.start({"OURS_GPUDET_JUNK": f"{flash:#x}:0x1000"})
        before = m.read(flash, 64)
        m.write(PLAIN_TGT, bytes(64))
        m.submit(flash, PLAIN_TGT)
        m.submit(flash, PLAIN_TGT)
        self.assertEqual(m.read(flash, 64), before, "the flash is not filled")
        log = self.finish(m)
        self.assertIn("resolve junk ready=0", log)

    def test_junk_negative_scaled(self):
        log, _ = self.junk_run(SRC_H, SRECT, SCALED)
        self.assertFalse(self.flags(log, "junk"), log)
        self.assertIn("flags junk=0", log)
        self.assertRegex(log, r"texels_checked=([1-9]\d{2,})", "the upscaled blit read the window")

    # ---- stale, stale-target, inval-drop: CPU stores and SCB cache writes by core 0 (TCG program) ----
    STALE_ENV = {"OURS_GPUDET_STALE": f"{STALE_WIN:#x}:0x10000"}
    DATA = PSRAM + NC + (25 << 16)  # glyph bytes the program copies from (outside every window)

    def kick(self, src, tgt):
        s = stream(src, tgt)
        return [("w32", GPU + CMDBUF_ADDRESS, CMD), ("w32", GPU + CMDBUF_SIZE, len(s) // 8)], {CMD: s}

    def stale_src_ops(self, clean):
        ops = [("w32", DCCMVAC, PSRAM),                       # first core-0 op resolves the window: shadow = RAM
               ("copy", STALE_SRC, self.DATA, len(GLYPH))]          # CPU writes through the cacheable alias
        if clean:
            ops += [("w32", DCCMVAC, a) for a in range(STALE_SRC, STALE_SRC + len(GLYPH) + 3, 32)]
        k, blobs = self.kick(STALE_SRC + NC, PLAIN_TGT)     # GPU reads the non-cacheable alias
        blobs[self.DATA] = GLYPH + bytes(-len(GLYPH) % 4)
        return ops + k, blobs

    def test_stale_positive_no_clean(self):
        ops, blobs = self.stale_src_ops(False)
        log = run_program(EXE, self.STALE_ENV, ops, blobs)
        f = self.flags(log, "stale")
        self.assertTrue(f, log)
        self.assertIn(f"addr={STALE_SRC:#x}", f[0])
        self.assertRegex(log, r"core 0 cache ops: DCCMVAC=1\b")

    def test_stale_negative_cleaned(self):
        ops, blobs = self.stale_src_ops(True)
        log = run_program(EXE, self.STALE_ENV, ops, blobs)
        self.assertFalse(self.flags(log, "stale"), log)
        self.assertIn("flags stale=0", log)
        self.assertIn("submits=1", log)

    def test_stale_one_flag_per_line(self):
        ops, blobs = self.stale_src_ops(False)
        k, _ = self.kick(STALE_SRC + NC, PLAIN_TGT)
        log = run_program(EXE, self.STALE_ENV, ops + k, blobs)       # same uncleaned bytes read by two submits
        n = len(self.flags(log, "stale"))
        lines = len(range(STALE_SRC & ~31, STALE_SRC + len(GLYPH), 32))
        self.assertTrue(1 <= n <= lines, f"{n} flags for {lines} lines\n" + log)
        self.assertIn("submits=2", log)

    def stale_tgt_ops(self, clean):
        tx, ty, w, h = RECT
        rows = [STALE_TGT + (ty + r) * TGT_STRIDE + tx * 2 for r in range(h)]   # format 0x101: 2 bytes per pixel
        ops = [("w32", DCCMVAC, PSRAM)]
        for a in rows:                                              # CPU paints the destination first
            base = a & ~3
            ops += [("w32", x, int.from_bytes(bytes([0x40]) * 4, "little")) for x in range(base, a + w * 2, 4)]
        if clean:
            for a in rows:
                ops += [("w32", DCCMVAC, l) for l in range(a & ~31, a + w * 2, 32)]
        k, blobs = self.kick(PLAIN_SRC, STALE_TGT + NC)
        blobs[PLAIN_SRC] = b"\xff" * (SRC_W * SRC_H + 1)
        return ops + k, blobs

    def test_stale_target_positive(self):
        ops, blobs = self.stale_tgt_ops(False)
        log = run_program(EXE, self.STALE_ENV, ops, blobs)
        self.assertTrue(self.flags(log, "stale-target"), log)

    def test_stale_target_negative(self):
        ops, blobs = self.stale_tgt_ops(True)
        log = run_program(EXE, self.STALE_ENV, ops, blobs)
        self.assertFalse(self.flags(log, "stale-target"), log)
        self.assertIn("flags stale-target=0", log)
        self.assertIn("submits=1", log)

    def inval_ops(self, clean_first):
        ops = [("w32", DCCMVAC, PSRAM), ("w32", STALE_WIN + 0x40, int.from_bytes(b"inv!", "little"))]
        if clean_first:
            ops.append(("w32", DCCMVAC, STALE_WIN + 0x40))
        ops.append(("w32", DCIMVAC, STALE_WIN + 0x40))
        return ops

    def test_inval_drop_positive(self):
        log = run_program(EXE, self.STALE_ENV, self.inval_ops(False), {})
        f = self.flags(log, "inval-drop")
        self.assertTrue(f, log)
        self.assertIn("CPU or DMA write", f[0])

    def test_inval_drop_negative(self):
        log = run_program(EXE, self.STALE_ENV, self.inval_ops(True), {})
        self.assertFalse(self.flags(log, "inval-drop"), log)
        self.assertIn("flags inval-drop=0", log)
        self.assertRegex(log, r"core 0 cache ops: DCIMVAC=1 DCCMVAC=2\b")

    def test_off_program_silent(self):
        log = run_program(EXE, {}, self.inval_ops(False), {})
        self.assertNotIn("gpu-detect", log)

    # ---- refusals ----
    def test_mttcg_refused(self):
        rc = []
        log = run_program(EXE, self.STALE_ENV, self.inval_ops(False), {}, timing=(), rc=rc)
        self.assertEqual(rc, [1], log)
        self.assertIn("single-threaded TCG", log)

    def test_single_thread_without_icount_accepted(self):
        rc = []
        log = run_program(EXE, self.STALE_ENV, self.inval_ops(False), {}, timing=("-accel", "tcg,thread=single"), rc=rc)
        self.assertNotIn("refused", log)
        self.assertIn("gpu-detect: on", log)
        self.assertTrue(self.flags(log, "inval-drop"), log)

    def test_verify_refused(self):
        m = self.start({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000", "MIBAND_GPU_VERIFY": "1"})
        m.process.wait(timeout=10)
        self.assertEqual(m.process.returncode, 1)
        self.assertIn("MIBAND_GPU_VERIFY", m.log())

    def test_alias_overlap_refused(self):
        # the same bytes through the non-cacheable (JUNK) and cacheable (STALE) aliases: guest ranges differ, memory is one
        m = self.start({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000",
                        "OURS_GPUDET_STALE": f"{JUNK_WIN - NC:#x}:0x8000"})
        m.write(PLAIN_TGT, bytes(64))
        try:
            m.submit(JUNK_WIN, PLAIN_TGT)
        except Exception:
            pass
        m.process.wait(timeout=10)
        self.assertEqual(m.process.returncode, 1)
        self.assertIn("same memory", m.log())

    def test_guest_window_overlap_refused(self):
        m = self.start({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000", "OURS_GPUDET_STALE": f"{JUNK_WIN + 0x4000:#x}:0x100"})
        m.process.wait(timeout=10)
        self.assertEqual(m.process.returncode, 1)
        self.assertIn("overlap", m.log())

    def test_bad_core_and_run_refused(self):
        for env in ({"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000", "OURS_GPUDET_CORE": "1x"},
                    {"OURS_GPUDET_JUNK": f"{JUNK_WIN:#x}:0x8000", "OURS_GPUDET_JUNK_RUN": "8zz"}):
            m = self.start(env)
            m.process.wait(timeout=10)
            self.assertEqual(m.process.returncode, 1, env)
            self.assertIn("refused", m.log())

    # ---- switch parsing ----
    def test_bad_switch_refused(self):
        m = self.start({"OURS_GPUDET_STALE": f"{STALE_WIN + 1:#x}:0x100"})
        m.process.wait(timeout=10)
        self.assertEqual(m.process.returncode, 1)
        self.assertIn("refused", m.log())


if __name__ == "__main__":
    unittest.main()
