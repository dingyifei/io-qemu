#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the GPU model's picture formats (hw/arm/miband_gpu.c), no emulator. One compiler or test process at a time.
# usage: tests/ours/run-gpu-formats-test.sh <QEMU build folder> [--teeth]      exit 0 = pass
# The build folder is only read: its compile command for miband_gpu.c gives the flags. --teeth also runs the test on broken copies
# of the model, one change each, and fails if the test does not notice one of them.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); B=$(cd "${1:?build folder}" && pwd) || exit 2
D=$(mktemp -d) || exit 1; trap 'rm -rf "$D"' EXIT
python3 -I -B "$HERE/gpu_formats_expect.py" "$D/gpu_formats_expect.h" || exit 1
python3 -I -B - "$B" "$HERE" "$D" > "$D/cc.sh" <<'P' || exit 1
import json, re, shlex, sys
b, here, d = sys.argv[1:]
c, = [e for e in json.load(open(b + '/compile_commands.json')) if e['file'].endswith('/hw/arm/miband_gpu.c')]
a = shlex.split(c['command']); out = []; i = 0
while i < len(a):
    if a[i] in ('-MQ', '-MF', '-o', '-c'): i += 2; continue
    if a[i] != '-MD': out.append(a[i])
    i += 1
out += ['-Wno-unused-function', '-Wno-missing-prototypes', '-Wno-strict-prototypes', '-I' + d, '-iquote', here + '/../../hw/arm',
        '-include', 'stdbool.h', '-c', here + '/gpu_formats_test.c']
libs = sorted({m.group(1) for x in a for m in [re.match(r'-I(/.*?/glib/[^/]+)/', x)] if m})
print('cd %s && %s "$@"' % (shlex.quote(b), shlex.join(out)))
print('# glib ' + (libs[0] if libs else ''))
P
GLIB=$(sed -n 's/^# glib //p' "$D/cc.sh")
build() { nice -n 15 bash "$D/cc.sh" -o "$D/t.o" "$@" > "$D/cc.txt" 2>&1 && nice -n 15 cc -o "$D/t" "$D/t.o" ${GLIB:+-L"$GLIB/lib"} -lglib-2.0 -lm >> "$D/cc.txt" 2>&1; }
build || { cat "$D/cc.txt"; echo "BUILD FAILED"; exit 1; }
nice -n 15 "$D/t" || exit 1
[ "${2:-}" = --teeth ] || exit 0
bad=0
tooth() {   # tooth NAME OLD NEW [N]: change OLD (it must be there exactly N times, 1 if not given) into NEW; the test must fail, for a pixel or a refusal
  python3 -I -B - "$HERE/../../hw/arm/miband_gpu.c" "$D/broken.c" "$2" "$3" "${4:-1}" <<'P' || { echo "TOOTH $1: the line to break was not found ${4:-1} time(s)"; bad=1; return; }
import sys
s = open(sys.argv[1]).read()
if s.count(sys.argv[3]) != int(sys.argv[5]): sys.exit(1)
open(sys.argv[2], 'w').write(s.replace(sys.argv[3], sys.argv[4]))
P
  build "-DGPU_MODEL_C=\"$D/broken.c\"" || { head -5 "$D/cc.txt"; echo "TOOTH $1: the broken copy does not compile"; bad=1; return; }
  if nice -n 15 "$D/t" > "$D/out.txt" 2>&1; then echo "TOOTH $1: NOT NOTICED"; bad=1
  else echo "tooth $1: noticed, $(grep -c '^FAIL' "$D/out.txt") failed checks; first: $(sed -n 's/^FAIL [^ ]* //p' "$D/out.txt" | head -1)"; fi
}
RULE='return a25 == 0x01000700 || a25 == 0x01010700 ? 1 :'; SCALED='(a25 == 0x01000107 || a25 == 0x01010107 ||'   # H99: straight pictures, pictures stored scaled
tooth "01010700 high nibble first" 'return gpu->states[0xb00 + ((x & 1) ? packed >> 4 : packed & 15)];' 'return gpu->states[0xb00 + (((x & 1) != (kind == GPU_SOURCE_INDEX4_LINEAR)) ? packed >> 4 : packed & 15)];'
tooth "01010700 2x2 taps" 'if (kind == GPU_SOURCE_INDEX4_LINEAR || kind == GPU_SOURCE_BGRA8888_LINEAR) {' 'if (kind == GPU_SOURCE_BGRA8888_LINEAR) {'
tooth "01010700 not turned in y" 'float u = (c0 + x0 * x + y0 * y) *' 'float u = (c0 + x0 * x) *' 2
tooth "01010107 2x2 taps" 'if (kind == GPU_SOURCE_INDEX4_LINEAR || kind == GPU_SOURCE_BGRA8888_LINEAR) {' 'if (kind == GPU_SOURCE_INDEX4_LINEAR) {'
tooth "01000107 and 01010107 read as straight" "$RULE" 'return a25 == 0x01000700 || a25 == 0x01010700 || a25 == 0x01000107 || a25 == 0x01010107 ? 1 :'
tooth "01010107 read as straight" "$RULE" 'return a25 == 0x01000700 || a25 == 0x01010700 || a25 == 0x01010107 ? 1 :'
tooth "01000107 read as straight" "$RULE" 'return a25 == 0x01000700 || a25 == 0x01010700 || a25 == 0x01000107 ? 1 :'
tooth "01000107: pen alpha on the alpha only, as before" "$SCALED" '(a25 == 0x01010107 ||'
tooth "01010107: pen alpha on the alpha only" "$SCALED" '(a25 == 0x01000107 ||'
tooth "01010700 read as stored scaled" "$RULE" 'return a25 == 0x01000700 ? 1 : a25 == 0x01010700 ? 2 :'
tooth "01010107 and 01010700 with any paint mode" 'if (gpu->states[0xa00] != 0x0000a101) {' 'if (false) {' 2
tooth "e101 without the pen alpha on the colour" 'return 2;   /* H97: the A8 glyph arithmetic of 0xa101 */' 'return 0;'
tooth "e101 on every source" 'return mode == 0x0000e101 && a25 == 0x01000102;' 'return mode == 0x0000e101;'
tooth "e101 forgotten in the fast path" 'paint->multiply = ours_image_multiply(mode, gpu->states[0xa25]);' 'paint->multiply = (mode & 0x7000) == 0x2000;'
tooth "01011107 checks each texel alone" 'if (translucent && coloured) {' 'if (false) {'
tooth "01011107 only opaque, as before" 'if (translucent && coloured) {' 'if (translucent) {'
[ $bad = 0 ] && echo "teeth: every broken copy was noticed"; exit $bad
