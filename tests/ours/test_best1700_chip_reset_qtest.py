# SPDX-License-Identifier: GPL-2.0-or-later
"""Chip-reset trap (HARNESS ASSUMPTION H86, OURS_CHIP_RESET=1), reset injection
(H90, OURS_CHIP_RESET_INJECT and the scenario action chip-reset), the NOR
remap windows (H89, OURS_FLASH_REMAP=1) and the boot remap preset (H91,
OURS_BOOT_REMAP=1), qtest only.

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
  * any value other than 1 is refused at start;
  * reset injection: a list of entries fires one trapped reset each at its
    virtual time; a bits entry ORs its bits into AON 0x38 and clears the bits
    of the profile key chip_reset.inject_clear; a bits-0 entry and the plain
    scenario action change nothing first, the clear mask included; a "z"
    entry sets AON 0x38 to 0 after the reset while RAM and NOR are kept;
    malformed lists, a list without the trap and a clear mask wider than 32
    bits or not a number are refused at start (with the trap on); the
    scenario action does the same from a scenario step, and is skipped when
    the trap is off;
  * NOR remap windows: an enabled window makes reads of one flash range, in the
    cached and the non-cached view, return the bytes of another; switching it
    off restores the plain view; a window whose target range would wrap at 32
    bits is not mapped;
  * boot remap preset: with made-up profile values, window 0 is on from the
    first boot when the preset has no condition; with a condition, it is off
    while the NOR word differs and on after a trapped reset once the guest
    has programmed the word; a missing or malformed key (also an optional key
    that is not a number), or the switch without OURS_FLASH_REMAP, is refused
    at start.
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

FLASH = 0x10000000         # the AP flash window of the public machine model (BEST1700_AP_BASE)
FLASH_NC = 0x30000000      # its non-cached alias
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
INJ_BITS = 0x00626000      # synthetic bits for an injected entry
INJ_CLEAR = 0x00604000     # synthetic profile value for chip_reset.inject_clear (clears bits of MODE1 and of INJ_BITS)
REMAP_START = 0x328000     # synthetic remap window start (flash offset)
REMAP_TARGET = 0x301000    # synthetic remap target (flash offset)
COND_ADDR = 0x2d7000       # synthetic flash offset of the preset's condition word
WRAP_TARGET = 0xffffe000   # a target so high that target + window size wraps at 32 bits
# the synthetic -kernel image starts with: initial SP = top of RAM - 16, reset vector = the machine's default AP entry
# (flash 0x1c0000, Thumb)
IMAGE_HEAD = struct.pack("<II", 0x27FFFFF0, 0x101C0009)


class Machine:
    def __init__(self, executable, env_extra, secure=False, bth=False, extra_args=()):
        self.temp = tempfile.TemporaryDirectory(prefix="chip-reset-qtest-")
        d = Path(self.temp.name)
        self.stderr_path = d / "qemu.stderr"
        self.stderr = self.stderr_path.open("wb")
        image = d / "synthetic-ap.bin"
        image.write_bytes(IMAGE_HEAD +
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
        if bth:
            # the second core boots its own image (a synthetic branch-to-self loop); some diagnostics need it
            bth_image = d / "synthetic-bth.bin"
            bth_image.write_bytes(b"\xfe\xe7" * 64)
            machine += ",bth-real-boot=on,bth-image=" + str(bth_image)
        cmd = [executable, "-M", machine, "-kernel", str(image),
               "-display", "none", "-monitor", "none", "-accel", "qtest",
               "-qtest", "stdio", "-serial", "null", "-nic", "none",
               "-qmp", f"unix:{d / 'qmp.sock'},server=on,wait=off"] + list(extra_args)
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
        self.assertEqual(m.read(FLASH + NOR_ADDR, 4), pattern,
                         "NOR program before the reset")
        self.seed(m)
        self.assertEqual(m.r32(AON + MARKER), 0xffff)
        # two consecutive 0x84 / 0xc8 pairs in one batch: one request
        m.command(f"writel {AON + 0x84:#x} 0x1", f"writel {AON + 0xc8:#x} 0x4000",
                  f"writel {AON + 0x84:#x} 0x1", f"writel {AON + 0xc8:#x} 0x4000")
        self.wait_reset(m)
        self.assertEqual(m.r32(AON + 0x38), MODE1, "AON 0x38 kept")
        self.assertEqual(m.read(FLASH + NOR_ADDR, 4), pattern, "NOR word kept")
        self.assertEqual(m.read(FLASH_NC + NOR_ADDR, 4), pattern, "NOR alias kept")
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
        self.assertEqual(m.read(FLASH + self.KADDR, 4), bytes(4), "loaded image bytes before")
        m.nor_program(self.KADDR, pattern)
        self.assertEqual(m.read(FLASH + self.KADDR, 4), pattern, "programmed before the reset")
        return pattern

    def test_trapped_reset_keeps_nor_inside_the_kernel_image(self):
        m = self.start({"OURS_CHIP_RESET": "1"}, secure=True)
        pattern = self._program_inside_kernel(m)
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0xc8, 0x4000)
        self.wait_reset(m)
        self.assertEqual(m.read(FLASH + self.KADDR, 4), pattern, "kept across the trapped reset")
        self.assertEqual(m.read(FLASH_NC + self.KADDR, 4), pattern, "alias kept")
        self.assertEqual(m.read(FLASH + self.KADDR + 0x100, 4), b"\xff" * 4, "erased bytes stay erased")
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
        self.assertEqual(m.read(FLASH + self.KADDR, 4), bytes(4), "loader rewrote the image")
        self.assertNotIn("AP NOR kept", m.log())

    # H90: reset injection.  Profiles and scenario files are written to a temporary folder of the test.
    def tmpfile(self, name, text):
        d = tempfile.TemporaryDirectory(prefix="chip-reset-inputs-")
        self.addCleanup(d.cleanup)
        path = Path(d.name) / name
        path.write_text(text)
        return str(path)

    def refused(self, env, expect):
        full = {k: v for k, v in os.environ.items() if not k.startswith("OURS_")}
        full.update(env)
        with tempfile.TemporaryDirectory() as d:
            img = Path(d) / "a.bin"
            img.write_bytes(bytes(64))
            r = subprocess.run([EXE, "-M", "miband-best1700", "-kernel", str(img),
                                "-display", "none", "-monitor", "none",
                                "-accel", "qtest", "-qtest", "null", "-nic", "none"],
                               env=full, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1, repr(env) + "\n" + r.stderr)
        self.assertIn(expect, r.stderr, repr(env))

    def test_inject_list_bits_plain_and_zero(self):
        prof = self.tmpfile("profile.json", json.dumps({"chip_reset.inject_clear": "%#x" % INJ_CLEAR}))
        m = self.start({"OURS_CHIP_RESET": "1", "OURS_FW_PROFILE": prof,
                        "OURS_CHIP_RESET_INJECT": "1:%x,3:0,5:z" % INJ_BITS})
        m.r32(AON + MARKER)
        log = m.log()
        self.assertEqual(log.count("ours-reset: inject armed"), 3, log)
        m.w32(AON + 0x38, MODE1)
        m.w32(RAM_WORD, 0xdeadbeef)
        m.nor_program(NOR_ADDR, PATTERN)
        want = (MODE1 | INJ_BITS) & ~INJ_CLEAR
        for entry, expect in ((1, want), (2, want), (3, 0)):
            m.w32(AON + MARKER, 0xffff)
            m.step(2_100_000)
            self.wait_reset(m)
            self.assertEqual(m.r32(AON + 0x38), expect, f"entry {entry}")
            self.assertEqual(m.r32(RAM_WORD), 0xdeadbeef, f"RAM kept after entry {entry}")
            self.assertEqual(m.read(FLASH + NOR_ADDR, 4), PATTERN, f"NOR kept after entry {entry}")
        log = m.log()
        self.assertEqual(log.count("ours-reset: request"), 3, log)
        self.assertIn("ours-reset: injected entry 1 ", log)
        self.assertIn(": %08x -> %08x (HARNESS ASSUMPTION H90)" % (MODE1, want), log)
        self.assertIn("ours-reset: request n=2 bootmode=%08x" % want, log)
        self.assertIn("ours-reset: boot-mode word set to 0 on every core (was %08x on the AP)" % want, log)
        self.assertIn("ours-reset: done n=3 bootmode=%08x cleared" % want, log)
        self.assertEqual(log.count("boot-mode word set to 0"), 1, log)
        self.assertIsNone(m.process.poll())
        for line in log.splitlines():
            if line.startswith("ours-reset:"):
                print("    stderr:", line)

    def test_inject_entry_while_pending_is_dropped(self):
        # two entries at the same virtual time: the second comes due while the first reset is pending
        m = self.start({"OURS_CHIP_RESET": "1", "OURS_CHIP_RESET_INJECT": "1:%x,1:z" % INJ_BITS})
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0x38, MODE1)
        m.step(2_100_000)
        self.wait_reset(m)
        log = m.log()
        self.assertEqual(log.count("ours-reset: request"), 1, log)
        self.assertIn("ours-reset: injected entry 2 dropped: a reset is already pending", log)
        self.assertEqual(m.r32(AON + 0x38), MODE1 | INJ_BITS, "no clear mask without the profile key; z entry dropped")

    def test_bits_zero_changes_nothing_first(self):
        # the clear mask has bits of MODE1, yet a bits-0 entry and the plain scenario action leave AON 0x38 as it was
        self.assertNotEqual(MODE1 & INJ_CLEAR, 0)
        prof = self.tmpfile("profile.json", json.dumps({"chip_reset.inject_clear": "%#x" % INJ_CLEAR}))
        scn = self.tmpfile("reset.scn", "ours-scenario v1\nstep first when time 1 do chip-reset\n")
        for env in ({"OURS_CHIP_RESET_INJECT": "1:0"}, {"OURS_SCENARIO": scn}):
            m = self.start(dict(env, OURS_CHIP_RESET="1", OURS_FW_PROFILE=prof))
            m.w32(AON + 0x38, MODE1)
            m.w32(AON + MARKER, 0xffff)
            m.step(20_000_000)
            self.wait_reset(m)
            self.assertEqual(m.r32(AON + 0x38), MODE1, "nothing changed first: %r" % env)
            log = m.log()
            self.assertIn("s: reset with the boot-mode word left at %08x (HARNESS ASSUMPTION H90)" % MODE1, log)
            self.assertEqual(log.count("ours-reset: request"), 1, log)
            m.close()

    def test_inject_bad_lists_are_refused(self):
        for bad in ("5:q", "5:z1", "5:1,", ",5:1", "5", "5:1,3:1", "-5:1", "5:-1", " 5:1", "5: 1",
                    "5:100000000", "86400001:1", ",".join("%d:1" % i for i in range(17))):
            self.refused({"OURS_CHIP_RESET": "1", "OURS_CHIP_RESET_INJECT": bad}, "OURS_CHIP_RESET_INJECT must be")
        self.refused({"OURS_CHIP_RESET_INJECT": "5:1"}, "OURS_CHIP_RESET_INJECT needs OURS_CHIP_RESET=1")
        prof = self.tmpfile("profile.json", json.dumps({"chip_reset.inject_clear": "%#x" % (1 << 32)}))
        self.refused({"OURS_CHIP_RESET": "1", "OURS_FW_PROFILE": prof}, "'chip_reset.inject_clear'")
        # present but not a number (the template's marker, a typo): an error naming the key, never "no mask"
        for bad, expect in (("FILL-IN", "which still reads FILL-IN"), ("0x0g", "reads \"0x0g\", which is not a number")):
            prof = self.tmpfile("profile.json", json.dumps({"chip_reset.inject_clear": bad}))
            self.refused({"OURS_CHIP_RESET": "1", "OURS_FW_PROFILE": prof}, "'chip_reset.inject_clear'")
            self.refused({"OURS_CHIP_RESET": "1", "OURS_FW_PROFILE": prof}, expect)
        # with the trap off the key is not read: the start goes on
        m = self.start({"OURS_FW_PROFILE": prof})
        m.r32(AON + MARKER)
        self.assertIsNone(m.process.poll(), m.log())

    def test_scenario_chip_reset_action(self):
        scn = self.tmpfile("reset.scn", "ours-scenario v1\n"
                           "step first when time 1 do chip-reset bits %#x\n"
                           "step second after first when elapsed 50 do chip-reset zero\n" % INJ_BITS)
        m = self.start({"OURS_CHIP_RESET": "1", "OURS_SCENARIO": scn})
        m.w32(AON + 0x38, MODE1)
        m.w32(AON + MARKER, 0xffff)
        m.step(20_000_000)      # without -icount the engine is looked at on a 10 ms tick
        self.wait_reset(m)
        self.assertEqual(m.r32(AON + 0x38), MODE1 | INJ_BITS, "bits ORed in and kept")
        m.w32(AON + MARKER, 0xffff)
        m.step(50_000_000)
        self.wait_reset(m)
        self.assertEqual(m.r32(AON + 0x38), 0, "zero: cleared after the reset")
        log = m.log()
        self.assertIn("ours-reset: scn first chip-reset ", log)
        self.assertIn("ours-reset: scn second chip-reset ", log)
        self.assertEqual(log.count("ours-reset: request"), 2, log)

    def test_scenario_chip_reset_action_without_the_trap_is_skipped(self):
        scn = self.tmpfile("reset.scn", "ours-scenario v1\nstep first when time 1 do chip-reset\n")
        m = self.start({"OURS_SCENARIO": scn})
        m.w32(AON + MARKER, 0xffff)
        m.step(20_000_000)
        deadline = time.monotonic() + 5
        while "action 0 skipped" not in m.log():
            self.assertLess(time.monotonic(), deadline, m.log())
            m.step(1_000_000)
            time.sleep(0.01)
        self.assertIn("scn first: action 0 skipped (chip-reset trap off, OURS_CHIP_RESET is not set)", m.log())
        self.assertEqual(m.r32(AON + MARKER), 0xffff, "no reset")

    # H89: remap windows of the NOR controller (window 0 here: start +0x70, end +0x80, target +0x90, enable bits +0xb0)
    def remap(self, m, start, end, target, enable):
        m.w32(FLASH_CTRL + 0x70, start)
        m.w32(FLASH_CTRL + 0x80, end)
        m.w32(FLASH_CTRL + 0x90, target)
        m.w32(FLASH_CTRL + 0xb0, enable)

    def test_remap_window_and_wrap_safe_bounds(self):
        m = self.start({"OURS_FLASH_REMAP": "1"})
        m.r32(AON + MARKER)
        self.assertIn("ours-remap: armed", m.log())
        m.nor_program(REMAP_TARGET, PATTERN)
        plain = m.read(FLASH + REMAP_START, 4)
        self.assertNotEqual(plain, PATTERN)
        self.remap(m, REMAP_START, REMAP_START + 0xfff, REMAP_TARGET, 3)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), PATTERN, "window on: cached view")
        self.assertEqual(m.read(FLASH_NC + REMAP_START, 4), PATTERN, "window on: non-cached view")
        self.assertEqual(m.read(FLASH + REMAP_TARGET, 4), PATTERN, "target itself unchanged")
        m.w32(FLASH_CTRL + 0xb0, 0)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), plain, "window off: plain view")
        log = m.log()
        self.assertEqual(log.count("ours-remap: idx 0 on"), 1, log)
        self.assertEqual(log.count("ours-remap: idx 0 off"), 1, log)
        # a target near the top of the 32-bit range: target + (end - start) wraps to a small number; not mapped
        self.remap(m, REMAP_START, REMAP_START + 0x2fff, WRAP_TARGET, 3)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), plain, "wrapping target refused")
        self.assertEqual(m.log().count("ours-remap: idx 0 on"), 1, m.log())
        self.assertIsNone(m.process.poll())

    # H91: the boot remap preset (window 0 programmed after every reset; values from a made-up profile)
    def test_boot_remap_preset_from_the_first_boot(self):
        # window: 4 KiB at REMAP_START reads the synthetic -kernel image at the machine's default code offset
        kernel = self.KADDR & ~0xfff
        prof = self.tmpfile("profile.json", json.dumps({"boot_remap.start": "%#x" % REMAP_START,
                                                        "boot_remap.end": "%#x" % (REMAP_START + 0xfff),
                                                        "boot_remap.target": "%#x" % kernel}))
        m = self.start({"OURS_FLASH_REMAP": "1", "OURS_BOOT_REMAP": "1", "OURS_FW_PROFILE": prof})
        image_head = IMAGE_HEAD
        self.assertEqual(m.read(FLASH + REMAP_START, 8), image_head, "window on at the first boot")
        self.assertEqual(m.read(FLASH_NC + REMAP_START, 8), image_head, "non-cached view too")
        log = m.log()
        self.assertIn("ours-boot-remap: armed: after every reset, window 0 = flash 0x%06x..0x%06x reads 0x%06x.."
                      % (REMAP_START, REMAP_START + 0xfff, kernel), log)
        self.assertEqual(log.count("ours-boot-remap: window 0 on before the guest runs"), 1, log)
        # the guest can still change the window: switching it off restores the plain view
        m.w32(FLASH_CTRL + 0xb0, 0)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), b"\xff" * 4)

    def test_boot_remap_preset_with_a_condition_word(self):
        cond = struct.unpack("<I", PATTERN)[0]
        prof = self.tmpfile("profile.json", json.dumps({"boot_remap.start": "%#x" % REMAP_START,
                                                        "boot_remap.end": "%#x" % (REMAP_START + 0xfff),
                                                        "boot_remap.target": "%#x" % REMAP_TARGET,
                                                        "boot_remap.if_offset": "%#x" % COND_ADDR,
                                                        "boot_remap.if_value": "%#x" % cond}))
        m = self.start({"OURS_CHIP_RESET": "1", "OURS_FLASH_REMAP": "1", "OURS_BOOT_REMAP": "1", "OURS_FW_PROFILE": prof})
        plain = m.read(FLASH + REMAP_START, 4)
        self.assertIn("ours-boot-remap: NOR word at 0x%06x = 0x%08x: no remap" % (COND_ADDR, (1 << 32) - 1), m.log())
        m.nor_program(REMAP_TARGET, bytes.fromhex("01020304"))
        m.nor_program(COND_ADDR, PATTERN)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), plain, "no window before the reset")
        m.w32(AON + MARKER, 0xffff)
        m.w32(AON + 0xc8, 0x4000)
        self.wait_reset(m)
        self.assertEqual(m.read(FLASH + REMAP_START, 4), bytes.fromhex("01020304"), "window on after the trapped reset")
        log = m.log()
        self.assertIn("ours-boot-remap: NOR word at 0x%06x = 0x%08x: window 0 on before the guest runs" % (COND_ADDR, cond), log)
        self.assertLess(log.index("AP NOR kept across the reset"), log.index("window 0 on before the guest runs"),
                        "the preset runs after the NOR restore")

    def test_boot_remap_refusals(self):
        good = {"boot_remap.start": "%#x" % REMAP_START, "boot_remap.end": "%#x" % (REMAP_START + 0xfff),
                "boot_remap.target": "%#x" % REMAP_TARGET}
        base = {"OURS_FLASH_REMAP": "1", "OURS_BOOT_REMAP": "1"}
        self.refused({"OURS_BOOT_REMAP": "1", "OURS_FW_PROFILE": self.tmpfile("p.json", json.dumps(good))},
                     "OURS_BOOT_REMAP=1 needs OURS_FLASH_REMAP=1")
        self.refused(dict(base, OURS_BOOT_REMAP="2"), "OURS_BOOT_REMAP must be exactly 1 (or unset/empty for off), got '2'")
        self.refused(base, "'boot_remap.start'")
        bad = (("boot_remap.end", REMAP_START + 0xffe),            # end + 1 not 4 KiB aligned
               ("boot_remap.start", REMAP_START + 0x800),          # start not aligned
               ("boot_remap.end", 16 << 20),                       # end outside the 16 MiB flash
               ("boot_remap.target", REMAP_TARGET + 0x800),        # target not aligned
               ("boot_remap.target", WRAP_TARGET),                 # target outside the flash (and target + size wraps)
               ("boot_remap.end", REMAP_START - 1))                # end below start
        for key, value in bad:
            prof = self.tmpfile("p.json", json.dumps(dict(good, **{key: "%#x" % value})))
            self.refused(dict(base, OURS_FW_PROFILE=prof), "must give a window the NOR controller maps")
        prof = self.tmpfile("p.json", json.dumps(dict(good, **{"boot_remap.if_offset": "%#x" % COND_ADDR})))
        self.refused(dict(base, OURS_FW_PROFILE=prof), "needs both 'boot_remap.if_offset' and 'boot_remap.if_value'")
        prof = self.tmpfile("p.json", json.dumps(dict(good, **{"boot_remap.if_offset": "%#x" % (COND_ADDR + 2),
                                                               "boot_remap.if_value": "1"})))
        self.refused(dict(base, OURS_FW_PROFILE=prof), "must be a 4-aligned flash offset")
        # a key that is present but not a number is an error that names it (the optional condition keys too), never "absent"
        cond = {"boot_remap.if_offset": "%#x" % COND_ADDR, "boot_remap.if_value": "1"}
        for key in ("boot_remap.if_offset", "boot_remap.if_value", "boot_remap.start", "boot_remap.target"):
            for bad, expect in (("FILL-IN", "'%s', which still reads FILL-IN" % key), ("0x0g", "'%s' in " % key)):
                prof = self.tmpfile("p.json", json.dumps(dict(good, **dict(cond, **{key: bad}))))
                self.refused(dict(base, OURS_FW_PROFILE=prof), expect)
        prof = self.tmpfile("p.json", json.dumps(dict(good, **{"boot_remap.if_offset": "FILL-IN", "boot_remap.if_value": "FILL-IN"})))
        self.refused(dict(base, OURS_FW_PROFILE=prof), "'boot_remap.if_offset', which still reads FILL-IN")


if __name__ == "__main__":
    unittest.main()
