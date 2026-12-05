# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""DRAFT QB wire adapter; all command/reply semantics live here. Mock proof only."""
import os
import re
import socket
import time
from pathlib import Path

ACTIONS = {
    "hello": "hello", "time": "time",
    "knob+1": "knob +1", "knob-1": "knob -1",
    "press": "crown press", "long": "crown long",
    "down": "crown down", "up": "crown up",
}
HELLO = ("ok ours-input v1 commands=hello,time,knob,crown,quit carrier=hook "
         "tick_ms=0 knob_step=400 tap_ms=200 long_ms=1800 "
         "knob=yes crown=yes not_implemented=fold,unfold")
MAX_LINE = 255

class ProtocolError(Exception):
    pass

def startup_socket(path):
    """CLI only: call ONCE before starting any thread. Never chdir per request."""
    p = Path(path).absolute()
    os.chdir(p.parent)
    if len(os.fsencode(p.name)) > 100:
        raise ValueError("socket basename too long")
    return p.name

# The knob step setter (`knob step N`, answered `ok step=N`) of the emulator's input socket.
def validate_counts(counts):
    if type(counts) is not int or not 1 <= counts <= 2047:
        raise ValueError("counts must be an integer from 1 to 2047")
    return counts

def encode_command(action, counts=None):
    if action == "step":
        line = ("knob step %d" % validate_counts(counts)).encode("ascii")
    elif action in ACTIONS and counts is None:
        line = ACTIONS[action].encode("ascii")
    else:
        raise ValueError("unsupported action")
    if len(line) > MAX_LINE:
        raise ValueError("command too long")
    return line + b"\n"

def parse_reply(action, raw, counts=None):
    if not raw.endswith(b"\n") or len(raw[:-1]) > 1024:
        raise ProtocolError("unterminated or oversized reply")
    try:
        line = raw[:-1].removesuffix(b"\r").decode("ascii")
    except UnicodeDecodeError:
        raise ProtocolError("invalid reply bytes") from None
    if any(ord(c) < 32 or ord(c) > 126 for c in line):
        raise ProtocolError("invalid reply bytes")
    if line.startswith("err "):
        return {"ok": False, "reply": line, "error": line[4:]}
    if action == "hello":
        if not line.startswith("ok ours-input v1 "):
            raise ProtocolError("invalid hello reply")
        fields = re.findall(r"(?:^| )knob_step=([^ ]+)", line)
        step = None
        if len(fields) == 1 and fields[0].isascii() and fields[0].isdecimal():
            candidate = int(fields[0])
            if 1 <= candidate <= 2047:
                step = candidate
        return {"ok": True, "reply": line, "knob_step": step}
    if action == "step":
        match = re.fullmatch(r"ok step=([0-9]+)", line)
        if not match:
            raise ProtocolError("invalid step acknowledgement")
        step = int(match[1])
        if not 1 <= step <= 2047 or (counts is not None and step != counts):
            raise ProtocolError("mismatched step acknowledgement")
        return {"ok": True, "reply": line, "step": step}
    words = line.split(" ")
    count = 2 if action in ("press", "long") else 1
    if len(words) != count + 1 or words[0] != "ok":
        raise ProtocolError("invalid numeric reply")
    if not all(w.isascii() and w.isdecimal() for w in words[1:]):
        raise ProtocolError("invalid nanoseconds")
    if count == 2 and int(words[2]) < int(words[1]):
        raise ProtocolError("release precedes press")
    # JSON must preserve nanoseconds as strings, never a JS Number.
    return {"ok": True, "reply": line, "ns": words[-1],
            "times_ns": words[1:]}

class Client:
    def __init__(self, endpoint, timeout=8.0):
        self.endpoint, self.timeout = endpoint, timeout

    def ask(self, action, counts=None):
        command = encode_command(action, counts)
        deadline = time.monotonic() + self.timeout
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(self.timeout)
                s.connect(self.endpoint)
                s.sendall(command)
                reply = bytearray()
                while b"\n" not in reply:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise TimeoutError
                    s.settimeout(remaining)
                    chunk = s.recv(1)
                    if not chunk:
                        raise ProtocolError("disconnected before reply")
                    reply.extend(chunk)
                    if len(reply) > 1025:
                        raise ProtocolError("oversized reply")
                return parse_reply(action, bytes(reply), counts)
        except (socket.timeout, TimeoutError):
            raise ProtocolError("socket timeout") from None
        except OSError:
            # Never leak local paths from an OSError to the browser/logs.
            raise ProtocolError("socket unavailable") from None

def mock_command(raw, state):
    """Mock parser: raw includes LF. Returns reply + optional held seconds."""
    if len(raw[:-1]) > MAX_LINE:
        return "err line-too-long", 0
    if b"\0" in raw:
        return "err bad-byte", 0
    try:
        line = raw[:-1].removesuffix(b"\r").decode("ascii")
    except UnicodeDecodeError:
        return "err bad-byte", 0
    if any(ord(c) < 32 and c != "\t" for c in line):
        return "err bad-byte", 0
    words = line.split()
    if not words:
        return "err empty-command", 0
    if len(words) > 4:
        return "err too-many-words", 0
    cmd = words[0]
    if cmd in ("hello", "time", "quit", "fold", "unfold"):
        if len(words) != 1:
            return "err unknown-command", 0
        if cmd == "hello":
            return HELLO.replace("knob_step=400", "knob_step=" + str(state.step)).replace(
                "knob=yes", "knob=" + ("yes" if state.knob else "no")).replace(
                "crown=yes", "crown=" + ("yes" if state.crown else "no")), 0
        if cmd == "time":
            return "ok " + str(state.ns()), 0
        if cmd == "quit":
            return "ok bye", 0
        return "err not-implemented no-fold-sensor-model-in-this-machine", 0
    if cmd == "knob":
        if len(words) == 3 and words[1] == "step":
            if (state.legacy or not words[2].isascii() or not words[2].isdecimal() or
                not 1 <= int(words[2]) <= 2047):
                return "err usage-knob-+1-or--1", 0
            if not state.running:
                return "err not-running", 0
            if not state.knob:
                return "err no-knob-device (OURS_KNOB is not set)", 0
            if state.step_reply is not None:
                return state.step_reply, 0
            state.step = int(words[2])
            return "ok step=%d" % state.step, 0
        if len(words) != 2 or words[1] not in ("+1", "-1"):
            return "err usage-knob-+1-or--1", 0
        if state.knob_replies:
            return state.knob_replies.pop(0), 0
    elif cmd == "crown":
        if len(words) != 2 or words[1] not in ("down", "up", "release", "press", "long", "long-press"):
            return "err usage-crown-down|up|press|long", 0
    else:
        return "err unknown-command", 0
    if not state.running:
        return "err not-running", 0
    if cmd == "knob" and not state.knob:
        return "err no-knob-device (OURS_KNOB is not set)", 0
    if cmd == "crown" and not state.crown:
        return "err no-crown-device (no miband-gpio-button with pin=1)", 0
    hold = 0
    if cmd == "crown":
        hold = {"press": .2, "long": 1.8, "long-press": 1.8}.get(words[1], 0)
    start = state.ns()
    if hold:
        return "ok %d %d" % (start, start + int(hold * 1_000_000_000)), hold
    return "ok " + str(start), 0
