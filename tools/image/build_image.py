#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Launcher: python3 -I tools/image/build_image.py {build,verify,inspect} ... (see README.md)."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ota_image.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
