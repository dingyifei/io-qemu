# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""Read only complete, numerically ordered indexed persistent eye panels."""
from pathlib import Path

MAX_INDEX = 16 * 1024 * 1024
MAX_PNG = 8 * 1024 * 1024

class Frames:
    def __init__(self, directory):
        self.root = Path(directory).resolve(strict=True)
        if not self.root.is_dir():
            raise ValueError("frames must be a directory")

    def read(self, name, maximum):
        p = self.root / name
        if p.resolve().parent != self.root:
            raise ValueError("frame outside explicit directory")
        with p.open("rb") as f:
            data = f.read(maximum + 1)
        if len(data) > maximum:
            raise ValueError("frame/index exceeds read bound")
        return data

    def rows(self):
        try:
            data = self.read("frames-index.tsv", MAX_INDEX)
        except FileNotFoundError:
            return []
        result = []
        # split drops any unterminated tail, including a half-written row.
        for raw in data.split(b"\n")[1:-1]:
            try:
                columns = raw.decode("ascii").split("\t")
                n, ms, mask, rows = map(int, columns[:4])
                if n < 1 or ms < 0 or mask not in (1, 2, 3) or rows < 1:
                    continue
                result.append((n, ms, mask, rows))
            except (ValueError, UnicodeDecodeError):
                continue
        return sorted(result, key=lambda r: r[0], reverse=True)

    def latest(self, panel):
        if panel not in (0, 1):
            raise ValueError("invalid panel")
        for n, ms, mask, rows in self.rows():
            if not mask & (1 << panel):
                continue
            name = "lcdc-panel-%03d-p%d.png" % (n, panel)
            try:
                data = self.read(name, MAX_PNG)
            except (OSError, ValueError):
                continue
            if data.startswith(b"\x89PNG\r\n\x1a\n") and data.endswith(b"IEND\xaeB\x60\x82"):
                return {"frame": n, "virtual_ms": str(ms), "panel": panel}, data
        return None, None
