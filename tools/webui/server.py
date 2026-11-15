# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""Loopback-only, explicit-input QB web scaffold. Never starts an emulator."""
import argparse
import json
import socket
import sys
import threading
from contextlib import nullcontext
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit, parse_qs

# -I deliberately excludes this directory: opt into only these sibling modules.
ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
from qb_protocol import Client, ProtocolError, ACTIONS, startup_socket, validate_counts
from frames import Frames

class UIHTTPServer(ThreadingHTTPServer):
    daemon_threads = False
    block_on_close = True

    def __init__(self, address, client, frames):
        if address[0] != "127.0.0.1":
            raise ValueError("only 127.0.0.1 binding is allowed")
        self.client, self.frames = client, frames
        self.knob_lock = threading.Lock()  # Wire operation lock, never a global browser preference.
        self.page = (ROOT / "index.html").read_bytes()
        super().__init__(address, Handler)

class Handler(BaseHTTPRequestHandler):
    server_version = "QBLocal/0.1"

    def setup(self):
        super().setup()
        self.connection.settimeout(10)

    def log_message(self, *args):
        pass  # No requested URLs, local paths or peer identifiers in logs.

    @property
    def origin(self):
        return "http://127.0.0.1:%d" % self.server.server_port

    def send(self, status, data, kind="application/json"):
        if kind == "application/json":
            data = json.dumps(data).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy",
                         "default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; "
                         "script-src 'unsafe-inline'; connect-src 'self'; "
                         "frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)
        self.close_connection = True

    def valid_host(self):
        if self.headers.get_all("Host") != [self.origin[7:]]:
            self.send(403, {"error": "invalid host"})
            return False
        return True

    def ask(self, action, counts=None):
        try:
            lock = self.server.knob_lock if action in ("hello", "step", "knob+1", "knob-1") else nullcontext()
            with lock:
                result = self.server.client.ask(action, counts)
            self.send(200, result)
        except ProtocolError as error:
            self.send(503, {"ok": False, "error": str(error)})

    def do_GET(self):
        if not self.valid_host():
            return
        target = urlsplit(self.path)
        if target.path == "/" and not target.query:
            self.send(200, self.server.page, "text/html; charset=utf-8")
        elif target.path in ("/api/time", "/api/hello") and not target.query:
            self.ask(target.path.removeprefix("/api/"))
        elif target.path == "/api/frames" and not target.query:
            try:
                panels = [self.server.frames.latest(p)[0] for p in (0, 1)]
                self.send(200, {"panels": panels})
            except (OSError, ValueError):
                self.send(503, {"error": "frame index unavailable"})
        elif target.path in ("/frame/0.png", "/frame/1.png"):
            query = parse_qs(target.query, keep_blank_values=True)
            if query and (set(query) != {"v"} or len(query["v"]) != 1 or
                          not query["v"][0].isascii() or not query["v"][0].isdecimal()):
                self.send(400, {"error": "invalid frame version"})
                return
            try:
                meta, data = self.server.frames.latest(int(target.path[7]))
                if data is None:
                    self.send(404, {"error": "no complete indexed panel"})
                else:
                    self.send(200, data, "image/png")
            except (OSError, ValueError):
                self.send(503, {"error": "frame index unavailable"})
        else:
            self.send(404, {"error": "unknown endpoint"})

    def do_POST(self):
        if not self.valid_host():
            return
        if (self.headers.get_all("Origin") != [self.origin] or
            self.headers.get("Sec-Fetch-Site", "same-origin") not in ("same-origin", "none")):
            self.send(403, {"error": "same-origin requests only"})
            return
        if self.path not in ("/api/action", "/api/step"):
            self.send(404, {"error": "unknown endpoint"})
            return
        if (self.headers.get_content_type() != "application/json" or
            self.headers.get("Transfer-Encoding") is not None):
            self.send(415, {"error": "JSON required"})
            return
        lengths = self.headers.get_all("Content-Length", [])
        try:
            if len(lengths) != 1:
                raise ValueError
            size = int(lengths[0])
            if not 0 < size <= 1024:
                raise ValueError
        except ValueError:
            self.send(400, {"error": "invalid body length"})
            return
        try:
            raw = self.rfile.read(size)
            if len(raw) != size:
                raise ValueError
            value = json.loads(raw)
            if self.path == "/api/step":
                if not isinstance(value, dict) or set(value) != {"counts"}:
                    raise ValueError
                counts = validate_counts(value["counts"])
            elif (not isinstance(value, dict) or set(value) != {"action"} or
                  not isinstance(value["action"], str) or value["action"] not in ACTIONS):
                raise ValueError
        except (ValueError, UnicodeDecodeError, socket.timeout):
            self.send(400, {"error": "unsupported action or invalid JSON"})
            return
        if self.path == "/api/step":
            self.ask("step", counts)
        else:
            self.ask(value["action"])

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", required=True, help="explicit UNIX socket; no environment fallback")
    parser.add_argument("--frames", required=True, help="explicit existing frames directory")
    parser.add_argument("--host", choices=["127.0.0.1"], default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--timeout", type=float, default=8)
    args = parser.parse_args()
    if not 0 <= args.port <= 65535 or not .05 <= args.timeout <= 120:
        parser.error("port/timeout outside allowed range")
    try:
        frames = Frames(Path(args.frames).absolute())
        endpoint = startup_socket(args.socket)  # before any thread; handles long absolute paths
        server = UIHTTPServer((args.host, args.port), Client(endpoint, args.timeout), frames)
    except (OSError, ValueError):
        parser.exit(2, "Startup failed: check explicit socket parent, frames directory and port.\n")
    print("QB UI listening on http://127.0.0.1:%d (explicit socket; no emulator lifecycle)" %
          server.server_port, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()

if __name__ == "__main__":
    main()
