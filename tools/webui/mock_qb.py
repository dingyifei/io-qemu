# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""Host-only synthetic QB peer. No emulator/device subprocess or I/O."""
import argparse
import os
import socketserver
import struct
import sys
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
from qb_protocol import startup_socket, mock_command

def tiny_png(gray):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(
            ">I", zlib.crc32(kind + data) & 0xffffffff)
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 0, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes([0, gray, gray]) * 2)) +
            chunk(b"IEND", b""))

def write_fixtures(directory):
    """Creates a NEW directory only; never clobbers any prior fixture."""
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=False)
    for panel, gray in ((0, 80), (1, 190)):
        with (directory / ("lcdc-panel-001-p%d.png" % panel)).open("xb") as f:
            f.write(tiny_png(gray))
    with (directory / "frames-index.tsv").open("x", encoding="ascii") as f:
        f.write("frame\tvirtual_ms\tcs_mask\trows\tp0\tp1\twin_start_p0\twin_start_p1\n")
        f.write("1\t0\t3\t2\t0,0,0,0\t0,0,0,0\t0\t0\n")

class State:
    def __init__(self, running=True, knob=True, crown=True, legacy=False, step=400):
        self.running, self.knob, self.crown = running, knob, crown
        self.legacy, self.step = legacy, step
        self.step_reply = None  # Explicit test-only error/malformed-ack injection.
        self.knob_replies = []  # Explicit test-only partial-repetition failure fixture.
        self.started = time.monotonic_ns()
        self.base = 9007199254740993  # Deliberately beyond JS Number's exact range.
        self.commands = []
        self.lock = threading.Lock()
        self.hold_started = threading.Event()
        self.silence = False
        self.disconnect = False

    def ns(self):
        # Synthetic wall-derived time, NOT guest time or replay semantics.
        return self.base + time.monotonic_ns() - self.started

class MockServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = False
    block_on_close = True

    def __init__(self, endpoint, state=None):
        self.endpoint = Path(endpoint).absolute()
        if self.endpoint.exists() or self.endpoint.is_symlink():
            raise ValueError("refusing existing socket path (including stale sockets)")
        self.state = state or State()
        self.closing = threading.Event()
        self.owned = None
        super().__init__(endpoint, MockHandler)
        stat = self.endpoint.lstat()
        self.owned = (stat.st_dev, stat.st_ino)
        os.chmod(self.endpoint, 0o600)

    def server_close(self):
        self.closing.set()
        super().server_close()
        if self.owned is not None:
            try:
                stat = self.endpoint.lstat()
                if (stat.st_dev, stat.st_ino) == self.owned:
                    self.endpoint.unlink()
            except FileNotFoundError:
                pass

class MockHandler(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(.1)
        buf = bytearray()
        overflow = False
        while not self.server.closing.is_set():
            try:
                data = self.request.recv(1)
            except TimeoutError:
                continue
            except OSError:
                break
            if not data:
                break  # partial final line is dropped, never dispatched
            if data != b"\n":
                if len(buf) < 256:
                    buf.extend(data)
                else:
                    overflow = True
                continue
            raw = bytes(buf) + b"\n"
            if overflow:
                reply, hold = "err line-too-long", 0
            else:
                with self.server.state.lock:
                    self.server.state.commands.append(raw)
                    # Retain a bounded mock diagnostics history.
                    del self.server.state.commands[:-256]
                reply, hold = mock_command(raw, self.server.state)
            buf.clear()
            overflow = False
            if self.server.state.disconnect:
                break
            if self.server.state.silence:
                self.server.closing.wait(2)
                continue
            if hold:
                self.server.state.hold_started.set()
                if self.server.closing.wait(hold):
                    break
            try:
                self.request.sendall(reply.encode("ascii") + b"\n")
            except OSError:
                break
            if reply == "ok bye":
                break

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", required=True)
    parser.add_argument("--frames", required=True, help="NEW synthetic fixture directory")
    parser.add_argument("--legacy", action="store_true", help="reject the knob step setter, as an older emulator binary does")
    parser.add_argument("--step", type=int, choices=range(1, 2048), default=400, metavar="1..2047")
    parser.add_argument("--stopped", action="store_true")
    parser.add_argument("--no-knob", action="store_true")
    parser.add_argument("--no-crown", action="store_true")
    args = parser.parse_args()
    try:
        frames = Path(args.frames).absolute()
        endpoint = startup_socket(args.socket)  # one startup chdir, before threads
        # Bind first: refusing an existing path must not create fixture files.
        server = MockServer(endpoint, State(not args.stopped, not args.no_knob, not args.no_crown,
                                            args.legacy, args.step))
        try:
            write_fixtures(frames)
        except (OSError, ValueError):
            server.server_close()
            raise
    except (OSError, ValueError):
        parser.exit(2, "Mock startup refused: use a new socket path and NEW fixture directory.\n")
    print("Mock QB ready (synthetic fixtures/time only; no emulator)", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()

if __name__ == "__main__":
    main()
