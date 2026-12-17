#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Second writing of the LINEAR picture rule (H98, H99) in exact arithmetic. Writes gpu_formats_expect.h for gpu_formats_test.c.
Made-up pictures, no firmware data. usage: gpu_formats_expect.py <out.h>"""
import random, struct, sys
from fractions import Fraction as F


def f32(x):
    """the nearest float32 of a number: its bits and its exact value"""
    b = struct.pack('<f', float(x))
    return struct.unpack('<I', b)[0], F(struct.unpack('<f', b)[0])


def steps(scale, at, size, shift):
    """driver, one axis: 1/scale texels per pixel from the middle of the first pixel, minus `shift`, over the source size"""
    step = 1 / scale
    return f32((step / 2 - shift - at * step) / size), f32(step / size)


def case(name, fmt, w, h, scale, rect, pen, texel, back, pack, turn=None):
    """turn = (cos, sin, middle of the picture on the target): a turned picture, sizes as above; None = upright"""
    rx, ry, rw, rh = rect
    (y0b, y0), (x1b, x1) = (0, F(0)), (0, F(0))
    if turn:        # target pixel middle -> back by the angle -> texels; u loses half a texel, v doesn't (LINEAR, H98)
        c, s, (mx, my) = turn
        dx, dy = F(1, 2) - mx, F(1, 2) - my
        (c0b, c0), (c1b, c1) = f32(((c * dx + s * dy) / scale + F(w, 2) - F(1, 2)) / w), f32(((c * dy - s * dx) / scale + F(h, 2)) / h)
        (x0b, x0), (y0b, y0), (x1b, x1), (y1b, y1) = (f32(v) for v in (c / scale / w, s / scale / w, -s / scale / h, c / scale / h))
    else:
        (c0b, c0), (x0b, x0) = steps(scale, rx, w, F(1, 2))
        (c1b, c1), (y1b, y1) = steps(scale, ry, h, F(0))
    want = []
    for y in range(ry, ry + rh):
        for x in range(rx, rx + rw):
            u, v = (c0 + x0 * x + y0 * y) * w, (c1 + x1 * x + y1 * y) * h
            s = [0, 0, 0, 0]                                  # B G R A
            if -1 < u < w and 0 <= v < h:
                i, row = u.numerator // u.denominator, int(v)
                part = u - i
                a, b = (texel(i + k, row) if 0 <= i + k < w else (0, 0, 0, 0) for k in (0, 1))
                s = [int(p * (1 - part) + q * part + F(1, 2)) for p, q in zip(a, b)]
            s = [(p * q + 127) // 255 for p, q in zip(s, (pen[2], pen[1], pen[0], pen[3]))]
            # the 4-bit palette is straight: colour x final alpha. A BGRA picture holds colour x its alpha: only the pen alpha is missing
            k = s[3] if fmt == 0x01010700 else pen[3]
            s = [(p * k + 127) // 255 for p in s[:3]] + [s[3]]
            rest = 255 - s[3]
            o = [min(255, (255 * p + d * rest + 127) // 255) for p, d in zip(s[:3], back)] + [s[3] + (back[3] * rest + 127) // 255]
            want.append(o[0] | o[1] << 8 | o[2] << 16 | o[3] << 24)
    data = pack()
    out = ['/* %s: %dx%d, scale %s */' % (name, w, h, scale),
           'static const uint32_t %s_states[] = {0x%08x, 0x%08x, 0x%08x, 0x%08x, 0x%08x, %d, %d, %d, %d, %d, %d, 0x%08x, 0x%08x, 0x%08x, 0x%08x}; '
           '/* a25 a18 a19 a1c a21 w h x y w h pen back a20 a1d */'
           % (name, fmt, c0b, c1b, x0b, y1b, w, h, rx, ry, rw, rh,
              pen[3] << 24 | pen[2] << 16 | pen[1] << 8 | pen[0], back[0] | back[1] << 8 | back[2] << 16 | back[3] << 24, y0b, x1b)]
    for label, values, form, kind in (('source', data, '%d', 'uint8_t'), ('want', want, '0x%08x', 'uint32_t')):
        out.append('static const %s %s_%s[] = {' % (kind, name, label))
        out += [','.join(form % v for v in values[i:i + 16]) + ',' for i in range(0, len(values), 16)]
        out.append('};')
    return out


rnd = random.Random(20240611)
# a 4-bit icon, 68x68 into 28x28 (LVGL scale 28 * 256 / 68 = 105), faded (pen alpha 0x75).
# The palette is straight: full colour also where the alpha is low. Runs of equal texels, so that edges and flat parts both occur.
pal = [(0, 0, 0, 0)] + [(80, 192, 48, 17 * i) for i in range(1, 16)]
icon = [[rnd.choice((0, 0, 15, 15, rnd.randrange(16))) for x in range(34) for k in range(2)] for y in range(68)]
out = ['/* written by gpu_formats_expect.py: do not edit */',
       'static const uint32_t icon_palette[] = {%s};' % ','.join('0x%08x' % (b | g << 8 | r << 16 | a << 24) for b, g, r, a in pal)]
out += case('icon', 0x01010700, 68, 68, F(105, 256), (5, 3, 28, 28), (255, 255, 255, 0x75), lambda x, y: pal[icon[y][x]],
            (10, 20, 200, 255), lambda: [r[x] | r[x + 1] << 4 for r in icon for x in range(0, 68, 2)])
# the same icon turned by the angle with cos 4/5, sin 3/5, about half size, round (20.31, 17.77) (odd numbers, so that no sample lies on an edge).
# The rectangle's corners lie outside the turned picture, so both occur.
out += case('ring', 0x01010700, 68, 68, F(4871, 10000), (0, 0, 40, 36), (255, 255, 255, 255), lambda x, y: pal[icon[y][x]],
            (10, 20, 200, 255), lambda: [0], (F(4, 5), F(3, 5), (F(2031, 100), F(1777, 100))))
# a BGRA layer, a little smaller and slightly faded; some texels translucent, no colour above its alpha (colour x alpha is stored)
layer = [[tuple(rnd.randrange(a + 1) for k in range(3)) + (a,) for x in range(32) for a in (rnd.choice((255, 255, 0, rnd.randrange(256))),)] for y in range(12)]
out += case('layer', 0x01010107, 32, 12, F(219, 256), (2, 1, 28, 11), (255, 255, 255, 0xfa), lambda x, y: layer[y][x],
            (255, 255, 255, 255), lambda: [c for r in layer for t in r for c in t])
open(sys.argv[1], 'w').write('\n'.join(out) + '\n')
