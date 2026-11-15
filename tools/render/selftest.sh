#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
# Self-test: synthetic frames folder, render twice, check byte-identity and size.
set -e
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
H=$(dirname "$0")
python3 - "$D" <<'PY'
import sys; from PIL import Image
d=sys.argv[1]; open(d+"/frames-index.tsv","w").write("frame\tvirtual_ms\tcs_mask\trows\ta\tb\tc\td\n1\t100\t3\t280\t0\t0\t0\t0\n2\t600\t1\t280\t0\t0\t0\t0\n")
for n,p,g in ((1,0,80),(1,1,160),(2,0,240)): Image.new("L",(540,280),g).save("%s/lcdc-panel-%03d-p%d.png"%(d,n,p))
open(d+"/p.log","w").write("# ours-input-log v2 long_ms=1800\n300000000\t1\tknob\t400\t0\t# k\n")
PY
python3 "$H/render.py" "$D" "$D/a.mp4" --to-ms 1000 --press-log "$D/p.log" --label T
python3 "$H/render.py" "$D" "$D/b.mp4" --to-ms 1000 --press-log "$D/p.log" --label T
cmp "$D/a.mp4" "$D/b.mp4"
ffprobe -v error -show_entries stream=width,height,pix_fmt -of csv=p=0 "$D/a.mp4" | grep -q "yuv420p" && ffprobe -v error -show_entries stream=width,height -of csv=p=0 "$D/a.mp4" | grep -q "2176,588"
echo selftest OK
