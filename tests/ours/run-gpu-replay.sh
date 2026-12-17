#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Compares this tree's GPU model with an older one on recorded command buffers, no emulator (what it shows: gpu_replay.c).
# usage: tests/ours/run-gpu-replay.sh <QEMU build folder> <old miband_gpu.c> FOLDER...   exit 0 = nothing the old model paints changed
# GPU_REPLAY_EXPECT=a25/a00[,...] before the command: draws whose pixels are meant to change; they are listed with their number (gpu_replay.c).
# FOLDER holds stream-*.bin (recorded with OURS_GPU_STREAM_DIR) or draw-NNN folders (the draw dump, MIBAND_AGGRESSIVE_DUMP_DIR/draw-inputs), made by the user from
# their own runs. No recording is part of this tree.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); B=$(cd "${1:?build folder}" && pwd) || exit 2; OLD=$(cd "$(dirname "${2:?old model}")" && pwd)/$(basename "$2"); shift 2
D=$(mktemp -d) || exit 1; trap 'rm -rf "$D"' EXIT
python3 -I -B - "$B" "$HERE" > "$D/cc.sh" <<'P' || exit 1
import json, re, shlex, sys
b, here = sys.argv[1:]
c, = [e for e in json.load(open(b + '/compile_commands.json')) if e['file'].endswith('/hw/arm/miband_gpu.c')]
a = shlex.split(c['command']); out = []; i = 0
while i < len(a):
    if a[i] in ('-MQ', '-MF', '-o', '-c'): i += 2; continue
    if a[i] != '-MD': out.append(a[i])
    i += 1
out += ['-fPIC', '-Wno-unused-function', '-Wno-missing-prototypes', '-iquote', here + '/../../hw/arm', '-include', 'stdbool.h', '-c', here + '/gpu_replay_model.c']
libs = sorted({m.group(1) for x in a for m in [re.match(r'-I(/.*?/glib/[^/]+)/', x)] if m})
print('cd %s && %s "$@"' % (shlex.quote(b), shlex.join(out)))
print('# glib ' + (libs[0] if libs else ''))
P
GLIB=$(sed -n 's/^# glib //p' "$D/cc.sh")
cp "$OLD" "$D/old.c"; cp "$HERE/../../hw/arm/miband_gpu.c" "$D/new.c"
for m in old new; do
  nice -n 15 bash "$D/cc.sh" -o "$D/$m.o" "-DGPU_MODEL_C=\"$D/$m.c\"" && nice -n 15 cc -shared -o "$D/$m.so" "$D/$m.o" ${GLIB:+-L"$GLIB/lib"} -lglib-2.0 -lm || { echo "BUILD FAILED"; exit 1; }
done
nice -n 15 cc -std=gnu11 -O2 -Wall -o "$D/replay" "$HERE/gpu_replay.c" || { echo "BUILD FAILED"; exit 1; }
bad=0
for f in "$@"; do
  if ls "$f"/draw-*/states-le.bin > /dev/null 2>&1; then echo "== $f: draws"; nice -n 15 "$D/replay" "$D/old.so" "$D/new.so" draws "$f"/draw-* || bad=1; continue; fi
  for how in "noise fast" "opaque fast" ${GPU_REPLAY_PER_PIXEL:+"noise per-pixel"}; do
    echo "== $f: $how"; (cd "$f" && find . -maxdepth 1 -name 'stream-*.bin' -print0 | sort -z | xargs -0 nice -n 15 "$D/replay" "$D/old.so" "$D/new.so" $how) > "$D/out" || bad=1
    grep -e '^refused before' -e '^meant to differ' "$D/out" | sort | uniq -c; grep -v -e '^refused before' -e '^meant to differ' -e '^total' "$D/out" | head -8; grep '^total' "$D/out"; grep -q '^total' "$D/out" || bad=1
  done
done
[ $bad = 0 ] && echo "REPLAY SAME" || echo "REPLAY DIFFERS"; exit $bad
