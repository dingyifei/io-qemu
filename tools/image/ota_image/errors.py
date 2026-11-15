# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Refusals of the image builder.  Every refusal carries a stable code and a message that names the facts."""


class Refusal(Exception):
    """The builder refuses to produce an image.  `code` is stable, the text is for people."""

    def __init__(self, code, message):
        super().__init__("REFUSED [%s]: %s" % (code, message))
        self.code = code
        self.message = message
