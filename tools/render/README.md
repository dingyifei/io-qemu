<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (C) 2026 the io-qemu authors -->
# render

Turns an emulator frame folder (`frames-index.tsv` plus `lcdc-panel-<n>-p<P>.png`, as written by the emulator frame dump) into an H.264 demo video. Host only; it never runs qemu and never writes into the frames folder.

    python3 render.py FRAMES_DIR OUT.mp4 [--fps 30] [--from-ms A] [--to-ms B] [--scale 2]
                      [--press-log LOG] [--label TEXT]

- Needs Python 3 with Pillow, and ffmpeg. Pillow composes the frames and pipes raw RGB to ffmpeg.
- Reads `frames-index.tsv` (ignores an unterminated last line). At each output tick (`from_ms + k*1000/fps`) each panel shows its newest `lcdc-panel-<n>-p<P>.png` with virtual_ms <= tick, considering only frames whose `cs_mask` has that panel's bit. Before a panel's first frame it is black.
- Panel 0 left, panel 1 right, 8 px gap (times scale), plus a top bar with the virtual time (s, 1 decimal), `--label`, and, with `--press-log` (format v2, virtual-ns column), the event name for 0.7 s after it: `knob +1`, `knob -1`, `crown press`, `crown long` (a crown down whose matching up is at least 0.9 * long_ms later). Overlay text turns yellow while an event shows.
- Scaling is uniform nearest-neighbour. The gray canvas has 3 samples per real pixel horizontally; this is not undone, so the picture is 3x too wide per real pixel. Default `--scale 2` gives 2176 x 588 (panel 540 x 280 canvas, each side scaled to 1080 x 560, 2 x 1080 + 8 px gap x 2 = 2176 wide; 280 x 2 + 14 px bar x 2 = 588 high; `--scale 1` gives 1088 x 294).
- Output: libx264, yuv420p, CRF 18, even size, `+faststart`, single thread, `-fflags +bitexact -flags:v +bitexact -map_metadata -1`. The same inputs give byte-identical files with the same ffmpeg build.
- Default `--to-ms` is the last indexed frame's time. Duration is (to-from) at the given fps.

Self-test: `./selftest.sh` builds a synthetic folder in a temp dir, renders twice, checks the two files are identical and the size is 2176x588 yuv420p.
