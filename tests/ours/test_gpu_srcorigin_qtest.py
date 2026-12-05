# SPDX-License-Identifier: GPL-2.0-or-later
"""GPU source origin, state 0xa2d (default on; OURS_GPU_SRC_ORIGIN=0 restores the old model), qtest only.
No firmware, no device. Run with the built emulator, from the top of the tree:

    MIBAND_BEST1700_QEMU=<qemu-system-arm> [MIBAND_BEST1700_QEMU_REF=<a qemu-system-arm without the source origin>] \\
        python3 tests/ours/test_gpu_srcorigin_qtest.py -v

Each test starts its own QEMU (qtest accelerator, synthetic image), one at a time. All GPU state is synthetic: a
16x8 image, an 8x4 source rectangle at origin (3,2) inside it, a 64x32 BGRA8888 target, and a rectangle-local matrix
computed from the rectangle. Addresses are test windows in the model's PSRAM.

The model reads 0xa2d as the origin (x low 16 bits, y high 16 bits, in texels) of the 0xa2f-sized source
rectangle inside the image at 0xa29 (the open VGLite driver sends the source rectangle origin in this state). The checks:
  * direct: an A8 point blit with origin (3,2) writes image texel (3+i, 2+j) at rectangle pixel (i,j);
  * every source format the model accepts, as a rectangle blit and as the pattern of a path draw:
      positive - origin (3,2) gives the same pixels as origin 0 on a copy of the 8x4 sub-image at (3,2)
                 (the copy is cut at texel level, so the odd x origin of INDEX4 keeps its nibble), and
                 differs from origin 0 on the whole image;
      negative - origin 0 gives the same pixels as with OURS_GPU_SRC_ORIGIN=0;
      escape   - with OURS_GPU_SRC_ORIGIN=0 origin (3,2) gives the same pixels as origin 0;
    the drawn area is one pixel larger than the rectangle on each side, so the border colour outside the
    rectangle is compared too (filter taps beyond the edge are not exercised here: texel-centre sampling
    and zero Gaussian side weights keep them inside or unweighted; see the edge tests below);
  * the same matrix with MIBAND_GPU_VERIFY=1 (reference per-pixel paths, compared with the fast paths: no mismatch),
    after the warm-up, so that every draw of the matrix is compared with the fast paths; the model's line
    "miband GPU verify on: draw 1 compared" must be in the log (a run in which verify never ran fails);
  * edge = rectangle edge (a model choice, inferred), pinned twice:
      - a bilinear blit sampled half a texel off the grid takes the border colour, not image texel x+8, at its
        right edge (exact value);
      - for every format and both draw kinds, sampled half a texel off the grid (filtered taps reach one texel
        beyond each rectangle edge) and with nonzero Gaussian side and corner weights, changing every image
        texel outside the rectangle changes no pixel;
  * bounds: an origin that moves the read one row past the end of PSRAM (blit and path), one texel past the
    stride, or to 0xffff,0xffff is rejected (nothing drawn); the exact fit at the very end of PSRAM draws; with
    OURS_GPU_SRC_ORIGIN=0 all of them draw as origin 0;
  * the LINEAR_PAD opacity check reads the row at the origin, not image row 0;
  * a binary without the source origin (MIBAND_BEST1700_QEMU_REF, optional) gives byte-identical pixels to this
    binary with OURS_GPU_SRC_ORIGIN=0 for nonzero origins, and to this binary's default for origin 0;
  * any value of OURS_GPU_SRC_ORIGIN other than 0, 1 or empty is refused at start.
"""

import hashlib
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_best1700_chip_reset_qtest import Machine, IMAGE_HEAD  # noqa: E402
from test_gpu_detect_qtest import machine_constant  # noqa: E402

EXE = os.environ.get("MIBAND_BEST1700_QEMU")
REF = os.environ.get("MIBAND_BEST1700_QEMU_REF")

GPU = machine_constant("BEST1700_GPU_BASE")
PSRAM = machine_constant("BEST1700_PSRAM_BASE")
PSRAM_SIZE = machine_constant("BEST1700_PSRAM_SIZE")
NC = 0x20 << 24                              # offset of the non-cacheable view of the same RAM
CMDBUF_ADDRESS, CMDBUF_SIZE = 0x500, 0x504
CMD = PSRAM + NC + (4 << 20)                 # command buffer
IMG1 = PSRAM + NC + (1 << 20)                # whole image
IMG2 = PSRAM + NC + (0x14 << 16)             # cut sub-image
TGT = PSRAM + NC + (2 << 20)                 # target
PSRAM_END = PSRAM + NC + PSRAM_SIZE
TW, TH, TFMT = 64, 32, 0x103                 # BGRA8888 target
TSTRIDE = TW * 4
IW, IH = 16, 8                               # whole image
OX, OY = 3, 2                                # origin (odd x on purpose)
SW, SH = 8, 4                                # rectangle; powers of two keep the matrix exact in float32
TX, TY = 20, 10                              # where the rectangle lands in the target
BLIT_MODE = (1 << 28) | 0x1101               # rectangle blit, source over
PATH_MODE = (1 << 28) | 0x1102               # path draw with an image pattern
ALL_ONES = (1 << 32) - 1


def fmt(top, filt, low):
    """0xa25 source format word: top byte, filter/tiling byte (bits 16..23), and the low 16 bits (format code)."""
    return (top << 24) | (filt << 16) | low


# name, 0xa25, bytes per texel ("nib" = 4-bit), sampling
FORMATS = [
    ("A8_LINEAR", fmt(1, 0x01, 0x102), 1, "lin"),
    ("A8_COVERAGE_H15", fmt(1, 0x00, 0x100), 1, "point"),
    ("BGR565_LINEAR_H15", fmt(1, 0x01, 0x105), 2, "lin"),
    ("A8_POINT", fmt(1, 0x00, 0x102), 1, "point"),
    ("INDEX4_POINT", fmt(1, 0x00, 0x700), "nib", "point"),
    ("INDEX8_POINT", fmt(1, 0x00, 0x900), 1, "point"),
    ("INDEX8_BILINEAR", fmt(1, 0x02, 0x900), 1, "lin"),
    ("BGRA8888_POINT", fmt(1, 0x00, 0x107), 4, "point"),
    ("BGRA8888_BILINEAR", fmt(1, 0x02, 0x107), 4, "lin"),
    ("BGRA8888_LINEAR_PAD", fmt(1, 0x01, 0x1107), 4, "pad"),
    ("BGR565_POINT", fmt(1, 0x00, 0x105), 2, "point"),
    ("BGR565_BILINEAR", fmt(1, 0x02, 0x105), 2, "lin"),
    ("BGRA5551_POINT", fmt(1, 0x00, 0x104), 2, "point"),
    ("BGRA5658_POINT", fmt(0x41, 0x00, 0x100), 3, "point"),
    ("BGRA5658_BILINEAR", fmt(0x41, 0x02, 0x100), 3, "lin"),
    ("BGR888_POINT", fmt(0x21, 0x00, 0x100), 3, "point"),
    ("BGR888_BILINEAR", fmt(0x21, 0x02, 0x100), 3, "lin"),
    ("BGR888_GAUSSIAN", fmt(0x21, 0x03, 0x100), 3, "gauss"),
]
A8_POINT = fmt(1, 0x00, 0x102)


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


class Gpu(Machine):
    """Machine with -d guest_errors,unimp (so qemu_log lines such as the VERIFY mismatch reach stderr)."""
    live = 0    # QEMUs this suite has running; the suite runs one at a time

    def __init__(self, exe, env_extra):
        import queue, threading
        if Gpu.live:
            raise RuntimeError("a second QEMU would run at once: close the previous machine first")
        Gpu.live += 1
        self.temp = tempfile.TemporaryDirectory(prefix="srcorigin-qtest-")
        d = Path(self.temp.name)
        self.stderr_path = d / "qemu.stderr"
        self.stderr = self.stderr_path.open("wb")
        image = d / "synthetic-ap.bin"
        image.write_bytes(IMAGE_HEAD + b"\xfe\xe7" + bytes(0x1000))
        env = {k: v for k, v in os.environ.items() if not k.startswith(("OURS_", "MIBAND_"))}
        env.update(env_extra)
        cmd = [exe, "-M", "miband-best1700", "-kernel", str(image), "-display", "none", "-monitor", "none",
               "-accel", "qtest", "-qtest", "stdio", "-serial", "null", "-nic", "none", "-d", "guest_errors,unimp"]
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr,
                                        text=True, bufsize=1, env=env)
        self.lines = queue.Queue()
        threading.Thread(target=self._reader, daemon=True).start()

    def close(self):
        """Idempotent: tests close a machine as soon as its draws are read, so this suite never holds two QEMUs."""
        if not getattr(self, "_closed", False):
            self._closed = True
            Gpu.live -= 1
            super().close()

    def write(self, a, data):
        for off in range(0, len(data), 0x4000):
            chunk = data[off:off + 0x4000]
            self.command(f"write {a + off:#x} {len(chunk)} 0x{chunk.hex()}")

    def submit(self, stream):
        self.write(CMD, stream)
        self.w32(GPU + CMDBUF_ADDRESS, CMD)
        self.w32(GPU + CMDBUF_SIZE, len(stream) // 8)
        self.step(1000)

    def warm_up(self):
        """The model logs and takes its per-pixel reference loop for the first 32 completions; pass them."""
        for _ in range(32):
            self.submit(struct.pack("<II", 0, 0))

    def draw(self, stream):
        self.write(TGT, bytes(TSTRIDE * TH))
        self.submit(stream)
        return self.read(TGT, TSTRIDE * TH)


# ---- images -----------------------------------------------------------------------------------------------------

def strides(bpp, width):
    """(memory stride, register stride) for width texels."""
    if bpp == "nib":
        m = (width + 1) // 2
        return m, m
    m = width * bpp
    return m, (m // 3 * 4 if bpp == 3 else m)


def make_image(name, bpp, seed):
    """IW x IH texels of seeded bytes; LINEAR_PAD sources are opaque (the model accepts no other)."""
    ms, _ = strides(bpp, IW)
    rnd = random.Random(f"{name}-{seed}")
    img = bytearray(rnd.randrange(256) for _ in range(ms * IH))
    if name.endswith("LINEAR_PAD"):
        for i in range(3, len(img), 4):
            img[i] = 255
    return bytes(img)


def cut(img, bpp, ox, oy, w, h):
    """Texel-level copy of the w x h sub-image at (ox, oy), packed at its own stride."""
    ms, _ = strides(bpp, IW)
    out = bytearray()
    for y in range(oy, oy + h):
        row = img[y * ms:(y + 1) * ms]
        if bpp == "nib":
            nibs = [(row[(ox + i) // 2] >> (4 * ((ox + i) & 1))) & 15 for i in range(w)]
            nibs += [0] * (len(nibs) & 1)
            out += bytes(nibs[i] | (nibs[i + 1] << 4) for i in range(0, len(nibs), 2))
        else:
            out += row[ox * bpp:(ox + w) * bpp]
    return bytes(out)


# ---- command streams --------------------------------------------------------------------------------------------

def states_stream(states):
    out = b""
    for reg, val in sorted(states.items()):
        out += struct.pack("<II", (3 << 28) | (1 << 16) | reg, val)
    return out


def palette_stream():
    rnd = random.Random("palette")
    words = [rnd.randrange(1 << 32) for _ in range(256)]
    out = struct.pack("<I", (3 << 28) | (256 << 16) | 0xb00) + struct.pack("<256I", *words)
    return out + bytes((-len(out)) % 8)


def matrix(sampling, h, half=False):
    """Rectangle-local, normalised map: target pixel (TX+i, TY+j) -> texel (i+d, j+d) of the rectangle,
    d = 0.5 for point sampling (a texel centre), 0 for filtered sampling (exactly on a texel, fraction 0)."""
    d = 0.5 if sampling == "point" or half else 0.0
    return {0xa18: f32((d - TX) / SW), 0xa19: f32((d - TY) / h), 0xa1a: f32(1.0), 0xa1c: f32(1 / SW), 0xa1d: 0,
            0xa1e: 0, 0xa20: 0, 0xa21: f32(1 / h), 0xa22: 0}


def draw_stream(kind, fmt_word, bpp, sampling, image, origin, width, height, half=False, extra=None,
                image_width=None):
    _, rs = strides(bpp, image_width or (width if image == IMG2 else IW))
    s = {0xa00: BLIT_MODE if kind == "blit" else PATH_MODE, 0xa02: ALL_ONES, 0xa10: TFMT, 0xa11: TGT,
         0xa12: TSTRIDE, 0xa13: TW | (TH << 16), 0xa25: fmt_word, 0xa27: 0, 0xa29: image, 0xa2b: rs,
         0xa2d: origin[0] | (origin[1] << 16), 0xa2f: width | (height << 16), 0xad1: 0,
         0xad3: 256, 0xad5: 0, 0xad7: 0}
    s.update(matrix(sampling, height, half))
    s.update(extra or {})
    x0, y0, x1, y1 = TX - 1, TY - 1, TX + width + 1, TY + height + 1    # one pixel around the rectangle
    if kind == "blit":
        body = struct.pack("<II", (4 << 28) | 1, 0) + struct.pack("<4H", x0, y0, x1 - x0, y1 - y0)
    else:
        s.update({0xa34: 1 << 20, 0xa39: 0, 0xa3a: 0, 0xa40: f32(1.0), 0xa41: 0, 0xa42: 0, 0xa43: 0,
                  0xa44: f32(1.0), 0xa45: 0})
        path = struct.pack("<hhh", 2, x0, y0) + struct.pack("<hhh", 4, x1, y0) + \
            struct.pack("<hhh", 4, x1, y1) + struct.pack("<hhh", 4, x0, y1) + struct.pack("<h", 0)
        path += bytes((-len(path)) % 8)
        body = struct.pack("<II", (4 << 28) | (len(path) // 8), 0) + path
    return palette_stream() + states_stream(s) + body + struct.pack("<II", 0, 0)


def change_outside(img, bpp, ox, oy, w, h, seed):
    """Copy of img in which every texel outside the w x h rectangle at (ox, oy) has different bytes."""
    ms, _ = strides(bpp, IW)
    rnd = random.Random(f"outside-{seed}")
    out = bytearray(img)
    for y in range(IH):
        for x in range(IW):
            if ox <= x < ox + w and oy <= y < oy + h:
                continue
            if bpp == "nib":
                out[y * ms + x // 2] ^= (1 + rnd.randrange(15)) << (4 * (x & 1))
            else:
                for b in range(bpp):
                    out[y * ms + x * bpp + b] ^= 1 + rnd.randrange(255)
    return bytes(out)


def rect_h(sampling):
    return 1 if sampling == "pad" else SH


def case_draws(m, kind, fmt_entry, seed=0):
    """Draw D1 (whole image, origin (OX,OY)), D0 (whole image, origin 0), D2 (cut image, origin 0)."""
    name, fmt_word, bpp, sampling = fmt_entry
    h = rect_h(sampling)
    img = make_image(name, bpp, seed)
    m.write(IMG1, img)
    m.write(IMG2, cut(img, bpp, OX, OY, SW, h))
    d1 = m.draw(draw_stream(kind, fmt_word, bpp, sampling, IMG1, (OX, OY), SW, h))
    d0 = m.draw(draw_stream(kind, fmt_word, bpp, sampling, IMG1, (0, 0), SW, h))
    d2 = m.draw(draw_stream(kind, fmt_word, bpp, sampling, IMG2, (0, 0), SW, h))
    return d1, d0, d2


def sha(b):
    return hashlib.sha256(b).hexdigest()[:16]


@unittest.skipUnless(EXE, "set MIBAND_BEST1700_QEMU")
class SourceOrigin(unittest.TestCase):
    def machine(self, env=None, exe=None):
        m = Gpu(exe or EXE, env or {})
        self.addCleanup(m.close)
        return m

    def matrix_run(self, env, warm):
        """All formats, both draw kinds. Returns {(kind, name): (d1, d0, d2)} and the machine's log."""
        m = self.machine(env)
        if warm:
            m.warm_up()
        out = {}
        for kind in ("blit", "path"):
            for entry in FORMATS:
                out[(kind, entry[0])] = case_draws(m, kind, entry)
        log = m.log()
        m.close()
        return out, log

    def check_positive(self, out):
        for (kind, name), (d1, d0, d2) in out.items():
            with self.subTest(kind=kind, fmt=name):
                self.assertTrue(any(d2), "nothing drawn (draw rejected?)")
                self.assertEqual(sha(d1), sha(d2), "origin (3,2) must sample the sub-image at (3,2)")
                self.assertNotEqual(sha(d1), sha(d0), "origin (3,2) must differ from origin 0")

    def test_direct_a8_texels(self):
        """Rectangle pixel (i,j) = image texel (3+i, 2+j); with the switch off, texel (i,j)."""
        img = bytes(1 + x + 16 * y for y in range(IH) for x in range(IW))
        for env, (ox, oy) in (({}, (OX, OY)), ({"OURS_GPU_SRC_ORIGIN": "0"}, (0, 0))):
            with self.subTest(env=env):
                m = self.machine(env)
                m.write(IMG1, img)
                t = m.draw(draw_stream("blit", A8_POINT, 1, "point", IMG1, (OX, OY), SW, SH))
                m.close()
                for j in range(-1, SH + 1):
                    for i in range(-1, SW + 1):
                        p = t[(TY + j) * TSTRIDE + (TX + i) * 4:][:4]
                        inside = 0 <= i < SW and 0 <= j < SH
                        want = 1 + (ox + i) + 16 * (oy + j) if inside else 0
                        self.assertEqual(p, bytes([want] * 4), f"pixel ({i},{j})")

    def test_positive_all_formats_fast_paths(self):
        out, _ = self.matrix_run({}, warm=True)
        self.check_positive(out)

    def test_positive_all_formats_verify_reference(self):
        """MIBAND_GPU_VERIFY=1: each draw is drawn by the reference paths and by the fast paths and compared. Warmed up:
        during the first 32 completions the model takes its reference loop in both drawings, which would compare the
        reference with itself. The model prints "verify on" once it has compared the first draw; without that line a
        clean log would look the same as a run in which verify never ran."""
        out, log = self.matrix_run({"MIBAND_GPU_VERIFY": "1"}, warm=True)
        self.check_positive(out)
        self.assertTrue("miband GPU verify on: draw 1 compared" in log, "verify did not run (no verify-on line in the log)")
        self.assertNotIn("verify MISMATCH", log)

    def test_negative_origin0_unchanged_and_escape(self):
        on, _ = self.matrix_run({}, warm=True)
        off, _ = self.matrix_run({"OURS_GPU_SRC_ORIGIN": "0"}, warm=True)
        for key in on:
            with self.subTest(kind=key[0], fmt=key[1]):
                self.assertEqual(sha(on[key][1]), sha(off[key][1]), "origin 0: default and switch-off must agree")
                self.assertEqual(sha(off[key][0]), sha(off[key][1]), "switch off: origin (3,2) must act as 0")

    def test_bilinear_edge_is_rectangle_edge(self):
        """Half-texel bilinear: the last column mixes rectangle texel 7 with the border colour (rectangle edge),
        not with image texel 3+8 (what an image-edge reading would give)."""
        name, fmt_word, bpp = "BGRA8888_BILINEAR", fmt(1, 0x02, 0x107), 4
        img = make_image(name, bpp, 1)
        m = self.machine()
        m.write(IMG1, img)
        m.write(IMG2, cut(img, bpp, OX, OY, SW, SH))

        def texel(x, y):
            return img[y * IW * 4 + x * 4:][:4]

        def mix(c00, c10, c01, c11):    # the model's formula at fx = fy = 0.5
            return bytes(int((a * 0.5 + b * 0.5) * 0.5 + (c * 0.5 + d * 0.5) * 0.5 + 0.5)
                         for a, b, c, d in zip(c00, c10, c01, c11))
        zero = bytes(4)
        x, y = OX + SW - 1, OY
        window = mix(texel(x, y), zero, texel(x, y + 1), zero)
        image_edge = mix(texel(x, y), texel(x + 1, y), texel(x, y + 1), texel(x + 1, y + 1))
        self.assertNotEqual(window, image_edge, "test data must tell the two readings apart")
        for kind in ("blit", "path"):
            with self.subTest(kind=kind):
                d1 = m.draw(draw_stream(kind, fmt_word, bpp, "lin", IMG1, (OX, OY), SW, SH, half=True))
                d2 = m.draw(draw_stream(kind, fmt_word, bpp, "lin", IMG2, (0, 0), SW, SH, half=True))
                last = TY * TSTRIDE + (TX + SW - 1) * 4
                self.assertEqual(d1[last:last + 4], window)
                self.assertEqual(sha(d1), sha(d2))

    def test_taps_beyond_rectangle_edge_ignore_image(self):
        """Half a texel off the grid, filtered taps reach one texel beyond every rectangle edge (and Gaussian side and
        corner weights are nonzero): the texels outside the rectangle must not change any pixel (rectangle edge)."""
        gauss = {0xad3: 128, 0xad5: 24, 0xad7: 8}
        m = self.machine()
        m.warm_up()
        for kind in ("blit", "path"):
            for name, fmt_word, bpp, sampling in FORMATS:
                # The filtered formats carry this test. For the point-sampled rows (the *_POINT formats and A8_COVERAGE_H15)
                # half=True changes nothing and no tap leaves the rectangle, so they cannot fail here: they are controls.
                h = rect_h(sampling)
                with self.subTest(kind=kind, fmt=name):
                    a = make_image(name, bpp, 2)
                    b = change_outside(a, bpp, OX, OY, SW, h, 2)
                    if name.endswith("LINEAR_PAD"):
                        b = bytes(255 if i % 4 == 3 else v for i, v in enumerate(b))
                    stream = draw_stream(kind, fmt_word, bpp, sampling, IMG1, (OX, OY), SW, h, half=True,
                                         extra=gauss)
                    m.write(IMG1, a)
                    da = m.draw(stream)
                    m.write(IMG1, b)
                    db = m.draw(stream)
                    self.assertTrue(any(da), "nothing drawn (draw rejected?)")
                    self.assertEqual(sha(da), sha(db), "a texel outside the rectangle changed a pixel")

    def test_bounds_out_of_range_origin_rejected(self):
        """The origin moves the read: one row past the end of PSRAM (blit and path), one texel past the stride, or
        0xffff,0xffff is rejected and draws nothing; the exact fit at the PSRAM end draws. With the switch off all draw
        as origin 0."""
        base = PSRAM_END - IW * IH                  # A8 image of IW x IH texels ending at the last PSRAM byte
        img = bytes(1 + i % 255 for i in range(IW * IH))
        cases = {   # name: (kind, image, origin, w, h); the image is IW texels wide (stride 16)
            "blit_exact_fit_at_end": ("blit", base, (IW - SW, IH - SH), SW, SH),
            "path_exact_fit_at_end": ("path", base, (IW - SW, IH - SH), SW, SH),
            "blit_past_end_y": ("blit", base, (0, 1), SW, IH),       # stride*h fits, stride*(oy+h) is one row too many
            "path_past_end_y": ("path", base, (0, 1), SW, IH),
            "blit_past_stride_x": ("blit", IMG1, (IW - SW + 1, 0), SW, SH),   # one texel past the stride
            "path_past_stride_x": ("path", IMG1, (IW - SW + 1, 0), SW, SH),
            "blit_huge": ("blit", IMG1, (0xffff, 0xffff), SW, SH),
            "path_huge": ("path", IMG1, (0xffff, 0xffff), SW, SH),
        }
        for env in ({}, {"OURS_GPU_SRC_ORIGIN": "0"}):
            m = self.machine(env)
            m.write(base, img)
            m.write(IMG1, img)
            out = {k: m.draw(draw_stream(kind, A8_POINT, 1, "point", image, o, w, h, image_width=IW))
                   for k, (kind, image, o, w, h) in cases.items()}
            m.close()
            for k, d in out.items():
                with self.subTest(env=env, case=k):
                    if env or "exact_fit" in k:
                        self.assertTrue(any(d), "must draw")
                    else:
                        self.assertFalse(any(d), "an out-of-range origin must be rejected, not drawn")

    def test_pad_opacity_check_reads_origin_row(self):
        """LINEAR_PAD sources must be opaque on the sampled row; that row is image row origin y, from texel origin x."""
        name, fmt_word, bpp = "BGRA8888_LINEAR_PAD", fmt(1, 0x01, 0x1107), 4
        opaque = make_image(name, bpp, 3)

        def clear_alpha(x, y):
            b = bytearray(opaque)
            b[y * IW * 4 + x * 4 + 3] = 0
            return bytes(b)
        cases = {"row0_transparent_draws": (clear_alpha(0, 0), True),
                 "origin_row_transparent_rejected": (clear_alpha(OX, OY), False)}
        m = self.machine()
        for kind in ("blit", "path"):
            for k, (img, want) in cases.items():
                with self.subTest(kind=kind, case=k):
                    m.write(IMG1, img)
                    d = m.draw(draw_stream(kind, fmt_word, bpp, "pad", IMG1, (OX, OY), SW, 1))
                    self.assertEqual(any(d), want)

    @unittest.skipUnless(REF, "set MIBAND_BEST1700_QEMU_REF to a binary without the source origin")
    def test_old_binary_equals_switch_off_and_origin0(self):
        def run(exe, env):
            m = self.machine(env, exe)
            m.warm_up()
            out = {(k, e[0]): case_draws(m, k, e) for k in ("blit", "path") for e in FORMATS}
            m.close()
            return out
        ref = run(REF, {})
        off = run(EXE, {"OURS_GPU_SRC_ORIGIN": "0"})
        on = run(EXE, {})
        for key in ref:
            with self.subTest(kind=key[0], fmt=key[1]):
                self.assertEqual([sha(x) for x in ref[key]], [sha(x) for x in off[key]],
                                 "old binary vs this binary with OURS_GPU_SRC_ORIGIN=0")
                self.assertEqual(sha(ref[key][1]), sha(on[key][1]), "origin 0: old binary vs this binary's default")
                self.assertEqual(sha(ref[key][2]), sha(on[key][2]), "origin 0 (cut image): old vs default")

    def test_bad_switch_value_refused(self):
        with tempfile.TemporaryDirectory(prefix="srcorigin-bad-") as t:
            image = Path(t) / "ap.bin"
            image.write_bytes(IMAGE_HEAD + b"\xfe\xe7" + bytes(0x1000))
            env = {k: v for k, v in os.environ.items() if not k.startswith(("OURS_", "MIBAND_"))}
            env["OURS_GPU_SRC_ORIGIN"] = "yes"
            p = subprocess.run([EXE, "-M", "miband-best1700", "-kernel", str(image), "-display", "none",
                                "-monitor", "none", "-accel", "qtest", "-qtest", "null", "-serial", "null",
                                "-nic", "none"], env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                               timeout=30)
        self.assertEqual(p.returncode, 1)
        self.assertIn("OURS_GPU_SRC_ORIGIN must be 0", p.stderr)


if __name__ == "__main__":
    unittest.main()
