# SPDX-License-Identifier: GPL-2.0-or-later
"""Chip-reset trap (HARNESS ASSUMPTION H86, OURS_CHIP_RESET=1), qtest only.

EMU-ONLY. No firmware, no device.  Run with the built emulator, from the
top of the tree:
    MIBAND_BEST1700_QEMU=<path to qemu-system-arm> \\
        python3 tests/ours/test_best1700_chip_reset_qtest.py -v

Each test starts its own QEMU process (qtest accelerator, synthetic image)
and keeps its files in a temporary directory.  Every address, image and
value here is synthetic, or a register, base address or default of the
public machine model (hw/arm/best1700*.c).

What is checked:
  * switch unset: a write of bit 14 to AON CMU 0xc8 is plain storage, no reset;
  * switch set: the write requests one system reset; repeats before the reset
    is processed give no second request; after the reset AON 0x38 keeps its
    whole word, a NOR word programmed through the flash controller and a RAM
    word are kept, and a sample of plain storage words of the AON CMU and
    the PSC (offsets picked by a fixed rule, see AON_SAMPLE) read 0; a later
    write requests a second reset;
  * with secure-boot, where the -kernel image is a ROM blob that QEMU's
    loader writes again at every system reset, a trapped reset keeps a word
    the guest programmed inside the -kernel range, and an untrapped reset
    (QMP system_reset) gets the loaded bytes back;
  * any value other than 1 is refused at start.
"""

import json
import os
import queue
import socket
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path
import struct

AON = 0x40080000
PSC = 0x40085000
FLASH_CTRL = 0x40190000
CMD, CTRL, TX, STATUS, CLEAR = 0, 4, 8, 12, 24
DUAL = 0x204
NOR_ADDR = 0x200000        # a synthetic NOR offset (2 MiB) outside the -kernel image
PATTERN = bytes.fromhex("5aa5c33c")   # a synthetic word to program
RAM_WORD = 0x20400000      # a synthetic RAM word
MODE1 = 0x0a5c0240         # a synthetic value for the boot-mode word AON 0x38
# Plain storage words that the machine reset returns to 0, picked by a fixed rule from the model alone: in the
# 4 KiB AON CMU window the model gives no offset above 0x1a4 a behaviour, so the sample is one word every 0x200
# bytes from 0x200 to 0xe00 and the test's reset marker is 0xf00; the PSC window is plain storage in this
# machine configuration, so its sample is one word every 0x400 bytes from 0x200.
AON_SAMPLE = tuple(range(0x200, 0x1000, 0x200))
PSC_SAMPLE = tuple(range(0x200, 0x1000, 0x400))
MARKER = 0xf00


class Machine:
    def __init__(self, executable, env_extra, secure=False):
        self.temp = tempfile.TemporaryDirectory(prefix="chip-reset-qtest-")
        d = Path(self.temp.name)
        self.stderr_path = d / "qemu.stderr"
        self.stderr = self.stderr_path.open("wb")
        image = d / "synthetic-ap.bin"
        # initial SP = top of RAM - 16, reset vector = the machine's default AP entry (flash 0x1c0000, Thumb)
        image.write_bytes(struct.pack("<II", 0x27FFFFF0, 0x101C0009) +
                          b"\xfe\xe7" + bytes(0x1000))
        env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        env.update(env_extra)
        machine = "miband-best1700"
        if secure:
            # secure-boot (flash behind the MPC view) with the machine's default offsets: the -kernel image at
            # flash 0x1c0000 and a 16-byte synthetic tee image at flash 0xc0000
            tee = d / "synthetic-tee.bin"
            tee.write_bytes(b"\xfe\xe7" * 8)
            machine += (",ap-flash-base=0x10000000,ap-code-offset=0x1c0000,ap-entry=0x101c0009,secure-boot=on,tee-image=" + str(tee) + ",tee-flash-base=0x10000000,"
                        "tee-code-offset=0xc0000,tee-entry=0x100c0001,boot-pc=0x100c0001")
        cmd = [executable, "-M", machine, "-kernel", str(image),
               "-display", "none", "-monitor", "none", "-accel", "qtest",
               "-qtest", "stdio", "-serial", "null", "-nic", "none",
               "-qmp", f"unix:{d / 'qmp.sock'},server=on,wait=off"]
        self.qmp_path = str(d / "qmp.sock")
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE,
                                        stderr=self.stderr, text=True,
                                        bufsize=1, env=env)
        self.lines = queue.Queue()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        for line in self.process.stdout:
            self.lines.put(line.rstrip())
        self.lines.put(None)

    def _reply(self, what):
        while True:
            try:
                r = self.lines.get(timeout=5)
            except queue.Empty:
                raise TimeoutError(what + "\n" + self.log())
            if r is None:
                raise RuntimeError(what + " (qemu ended)\n" + self.log())
            if r.startswith("IRQ "):
                continue
            if not r.startswith("OK"):
                raise RuntimeError(f"{what}: {r}")
            f = r.split(maxsplit=1)
            return f[1] if len(f) == 2 else None

    def command(self, *lines):
        """Send all lines in ONE write, then collect one reply per line."""
        self.process.stdin.write("".join(l + "\n" for l in lines))
        self.process.stdin.flush()
        return [self._reply(l) for l in lines]

    def r32(self, a):
        return int(self.command(f"readl {a:#x}")[0], 0)

    def w32(self, a, v):
        self.command(f"writel {a:#x} {v:#x}")

    def read(self, a, n):
        return bytes.fromhex(self.command(f"read {a:#x} {n}")[0][2:])

    def step(self, ns):
        self.command(f"clock_step {ns}")

    def qmp_system_reset(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(5)
        s.connect(self.qmp_path)
        f = s.makefile("rwb")
        json.loads(f.readline())
        for req in ({"execute": "qmp_capabilities"}, {"execute": "system_reset"}):
            f.write(json.dumps(req).encode() + b"\n")
            f.flush()
            while "return" not in json.loads(f.readline()):
                pass
        f.close()
        s.close()

    def log(self):
        self.stderr.flush()
        return self.stderr_path.read_text(errors="replace")

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        self.process.stdin.close()
        self.process.stdout.close()
        self.stderr.close()
        self.temp.cleanup()

    # NOR programming through the flash controller model (hw/arm/best1700_flash.c):
    # write enable, erase 4 KiB, write enable, page program.
    def _normal(self, opcode, address=0):
        self.w32(FLASH_CTRL + CTRL, self.r32(FLASH_CTRL + CTRL) & ~1)
        self.w32(FLASH_CTRL + 0x30, address >> 24)
        self.w32(FLASH_CTRL + CMD, opcode | ((address & 0xffffff) << 8))
        self.step(1000)

    def nor_program(self, address, data):
        self.w32(FLASH_CTRL + DUAL, 1 << 19)
        self._normal(0x06)
        self._normal(0x20, address)
        self.step(200000)
        self.w32(FLASH_CTRL + CLEAR, 3)
        for b in data:
            self.command(f"writeb {FLASH_CTRL + TX:#x} {b:#x}")
        self.w32(FLASH_CTRL + CTRL, len(data) << 12)
        self._normal(0x06)
        self._normal(0x02, address)
        self.step(50000)


EXE = os.environ.get("MIBAND_BEST1700_QEMU")


@unittest.skipUnless(EXE, "MIBAND_BEST1700_QEMU is not set")
class ChipResetQtest(unittest.TestCase):
    def start(self, env, secure=False):
        m = Machine(EXE, env, secure)
        self.addCleanup(m.close)
        return m

    def seed(self, m):
        m.w32(AON + 0x38, MODE1)
        for off in AON_SAMPLE + (MARKER,):
            m.w32(AON + off, 0xffff)
            self.assertEqual(m.r32(AON + off), 0xffff, f"AON {off:#x} is plain storage")
        for off in PSC_SAMPLE:
            m.w32(PSC + off, 0xffff)
            self.assertEqual(m.r32(PSC + off), 0xffff, f"PSC {off:#x} is plain storage")
        m.w32(RAM_WORD, 0xdeadbeef)

    def wait_reset(self, m):
        # The request is processed by the main loop; the marker word (seeded
        # 0xffff) reads 0 once best1700_reset has run.
        deadline = time.monotonic() + 10
        while m.r32(AON + MARKER) != 0:
            self.assertLess(time.monotonic(), deadline, "no reset\n" + m.log())
            time.sleep(0.01)

    def test_switch_unset_is_plain_storage(self):
        m = self.start({})
        self.seed(m)
        m.command(f"writel {AON + 0x84:#x} 0x1", f"writel {AON + 0xc8:#x} 0x4000")
        m.step(10_000_000)
        time.sleep(0.2)
        self.assertEqual(m.r32(AON + MARKER), 0xffff, "no reset without the switch")
        self.assertEqual(m.r32(AON + 0x38), MODE1)
        self.assertIsNone(m.process.poll())
        self.assertNotIn("ours-reset", m.log())

    def test_reset_keeps_0x38_nor_ram_and_resets_the_rest(self):
        m = self.start({"OURS_CHIP_RESET": "1"})
        m.r32(AON + MARKER)   # first reply: machine init (and its banner) is done
        self.assertIn("ours-reset: armed", m.log())
        pattern = PATTERN
        m.nor_program(NOR_ADDR, pattern)
        self.assertEqual(m.read(0x10000000 + NOR_ADDR, 4), pattern,
                         "NOR program before the reset")
        self.seed(m)
        self.assertEqual(m.r32(AON + MARKER), 0xffff)
        # two consecutive 0x84 / 0xc8 pairs in one batch: one request
        m.command(f"writel {AON + 0x84:#x} 0x1", f"writel {AON + 0xc8:#x} 0x4000",
                  f"writel {AON + 0x84:#x} 0x1", f"writel {AON + 0xc8:#x} 0x4000")
        self.wait_reset(m)
        self.assertEqual(m.r32(AON + 0x38), MODE1, "AON 0x38 kept")
        self.assertEqual(m.read(0x10000000 + NOR_ADDR, 4), pattern, "NOR word kept")
        self.assertEqual(m.read(0x30000000 + NOR_ADDR, 4), pattern, "NOR alias kept")
        self.assertEqual(m.r32(RAM_WORD), 0xdeadbeef, "RAM kept")
        for off in AON_SAMPLE + (MARKER, 0x84, 0xc8):
            self.assertEqual(m.r32(AON + off), 0, f"AON {off:#x} back at default")
        for off in PSC_SAMPLE:
            self.assertEqual(m.r32(PSC + off), 0, f"PSC {off:#x} back at default")
        log = m.log()
        self.assertEqual(log.count("ours-reset: request"), 1, log)
        self.assertEqual(log.count("ours-reset: done"), 1, log)
        self.assertIn("ours-reset: request n=1 bootmode=%08x" % MODE1, log)
        self.assertIn("0x84-seen=1", log)
        self.assertRegex(log, r"ours-reset: done n=1 bootmode=%08x kept t=\S+ s repeats=[01] " % MODE1)
        # the trap re-arms: a later write requests a second reset
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0xc8, 0x4000)
        self.wait_reset(m)
        log = m.log()
        self.assertIn("ours-reset: request n=2 bootmode=%08x" % MODE1, log)
        self.assertIn("0x84-seen=0", log.split("ours-reset: request n=2")[1])
        self.assertEqual(m.r32(AON + 0x38), MODE1)
        self.assertIsNone(m.process.poll())
        for line in m.log().splitlines():   # show the trap's log lines in verbose output
            if line.startswith("ours-reset:"):
                print("    stderr:", line)

    def test_other_bits_and_other_words_do_not_trigger(self):
        m = self.start({"OURS_CHIP_RESET": "1"})
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0xc8, 0x2000)        # line 13, not 14
        m.w32(AON + 0xcc, 0x4000)        # neighbour word
        m.command(f"writeb {AON + 0xc9:#x} 0x20")   # byte write: bit 13 of the word
        m.step(10_000_000)
        time.sleep(0.2)
        self.assertEqual(m.r32(AON + MARKER), 0xffff)
        self.assertNotIn("ours-reset: request", m.log())
        m.command(f"writeb {AON + 0xc9:#x} 0x40")   # byte write: bit 14 of the word
        self.wait_reset(m)
        self.assertIn("ours-reset: request n=1", m.log())

    def test_control_other_resets_still_clear_0x38(self):
        # negative control: a reset the trap did not request (QMP system_reset)
        # takes the old path, so AON 0x38 is cleared like every AON register
        m = self.start({"OURS_CHIP_RESET": "1"})
        self.seed(m)
        m.qmp_system_reset()
        self.wait_reset(m)
        self.assertEqual(m.r32(AON + 0x38), 0)
        self.assertNotIn("ours-reset: request", m.log())
        self.assertNotIn("ours-reset: done", m.log())

    def test_value_other_than_1_is_refused(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        env["OURS_CHIP_RESET"] = "2"
        with tempfile.TemporaryDirectory() as d:
            img = Path(d) / "a.bin"
            img.write_bytes(bytes(64))
            r = subprocess.run([EXE, "-M", "miband-best1700", "-kernel", str(img),
                                "-display", "none", "-monitor", "none",
                                "-accel", "qtest", "-qtest", "null", "-nic", "none"],
                               env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1)
        self.assertIn("OURS_CHIP_RESET must be exactly 1", r.stderr)


    # With secure-boot the -kernel image is a ROM blob that QEMU's loader writes again at every system reset;
    # a trapped reset must keep what the guest programmed inside that range.
    KADDR = 0x1c0800            # inside the synthetic -kernel image (loaded at 0x1c0000, 0x100a bytes, zeros here)

    def _program_inside_kernel(self, m):
        m.r32(AON + MARKER)
        pattern = PATTERN
        self.assertEqual(m.read(0x10000000 + self.KADDR, 4), bytes(4), "loaded image bytes before")
        m.nor_program(self.KADDR, pattern)
        self.assertEqual(m.read(0x10000000 + self.KADDR, 4), pattern, "programmed before the reset")
        return pattern

    def test_trapped_reset_keeps_nor_inside_the_kernel_image(self):
        m = self.start({"OURS_CHIP_RESET": "1"}, secure=True)
        pattern = self._program_inside_kernel(m)
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0xc8, 0x4000)
        self.wait_reset(m)
        self.assertEqual(m.read(0x10000000 + self.KADDR, 4), pattern, "kept across the trapped reset")
        self.assertEqual(m.read(0x30000000 + self.KADDR, 4), pattern, "alias kept")
        self.assertEqual(m.read(0x10000000 + self.KADDR + 0x100, 4), b"\xff" * 4, "erased bytes stay erased")
        self.assertRegex(m.log(), r"ours-reset: AP NOR kept across the reset \([1-9][0-9]* bytes undone")
        for line in m.log().splitlines():
            if line.startswith("ours-reset:"):
                print("    stderr:", line)

    def test_control_untrapped_reset_rewrites_the_kernel_image(self):
        # negative control: QMP system_reset takes the old path; the loader writes the -kernel bytes again
        m = self.start({"OURS_CHIP_RESET": "1"}, secure=True)
        self._program_inside_kernel(m)
        m.w32(AON + MARKER, 0xffff)
        m.qmp_system_reset()
        self.wait_reset(m)
        self.assertEqual(m.read(0x10000000 + self.KADDR, 4), bytes(4), "loader rewrote the image")
        self.assertNotIn("AP NOR kept", m.log())


if __name__ == "__main__":
    unittest.main()
