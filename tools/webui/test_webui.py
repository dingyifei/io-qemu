# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""Mock-only stdlib tests. All artifacts confined to --scratch."""
import argparse
import ast
import http.client
from html.parser import HTMLParser
import io
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest
from unittest.mock import patch
import uuid

SOURCE = Path(__file__).resolve().parent
sys.path.insert(0, str(SOURCE))
from qb_protocol import ACTIONS, Client, ProtocolError, encode_command, parse_reply, validate_counts
from mock_qb import MockServer, State, tiny_png, write_fixtures
from server import UIHTTPServer
from frames import Frames
import frames as frames_module

SCRATCH = None

def resolve_scratch(value):
    """Accept an explicit existing directory outside this tool's source directory."""
    message = "scratch must be an existing directory outside the tool source directory"
    try:
        root = Path(value).resolve(strict=True)
    except (OSError, RuntimeError, ValueError):
        raise ValueError(message) from None
    if not root.is_dir():
        raise ValueError(message)
    if root == SOURCE or SOURCE in root.parents or root in SOURCE.parents:
        raise ValueError(message)
    return root

def unique_dir(label):
    p = SCRATCH / (label + "-" + uuid.uuid4().hex[:10])
    p.mkdir()
    return p

def run_controller(test, scenario, origin=None):
    node = shutil.which("node")
    if not node:
        test.skipTest("Node unavailable; executable JS controller check skipped")
    html = (SOURCE / "index.html").read_text()
    pure = html.split("<script>", 1)[1].split("// DOM wiring:", 1)[0]
    js = pure + "\n" + (SOURCE / "test_knob.js").read_text()
    result = subprocess.run([node, "-", scenario] + ([origin] if origin else []),
                            input=js, text=True, capture_output=True, timeout=10)
    test.assertEqual(result.returncode, 0, result.stdout + result.stderr)

class LiveTest(unittest.TestCase):
    def setUp(self):
        self.folder = unique_dir("case")
        self.endpoint = self.folder.name + "/mock.sock"
        self.fixtures = self.folder / "frames"
        write_fixtures(self.fixtures)
        self.state = State()
        self.mock = MockServer(self.endpoint, self.state)
        self.mock_thread = threading.Thread(target=self.mock.serve_forever,
                                            kwargs={"poll_interval": .02})
        self.mock_thread.start()
        self.client = Client(self.endpoint, timeout=3)
        self.http = UIHTTPServer(("127.0.0.1", 0), self.client, Frames(self.fixtures))
        self.http_thread = threading.Thread(target=self.http.serve_forever,
                                            kwargs={"poll_interval": .02})
        self.http_thread.start()
        self.origin = "http://127.0.0.1:%d" % self.http.server_port

    def tearDown(self):
        self.http.shutdown()
        self.http.server_close()
        self.http_thread.join(3)
        self.mock.shutdown()
        self.mock.server_close()
        self.mock_thread.join(3)
        self.assertFalse(self.mock_thread.is_alive())
        self.assertFalse(self.http_thread.is_alive())
        self.assertFalse(Path(self.endpoint).exists())

    def request(self, method, path, body=None, headers=None):
        c = http.client.HTTPConnection("127.0.0.1", self.http.server_port, timeout=4)
        h = {"Origin": self.origin}
        h.update(headers or {})
        if isinstance(body, dict):
            body = json.dumps(body)
            h.setdefault("Content-Type", "application/json")
        try:
            c.request(method, path, body, h)
            r = c.getresponse()
            data = r.read()
            return r.status, data, dict(r.getheaders())
        finally:
            c.close()

    def test_all_button_mappings_and_held_reply_numbers(self):
        for action, command in ACTIONS.items():
            with self.subTest(action=action):
                status, raw, _ = self.request("POST", "/api/action", {"action": action})
                data = json.loads(raw)
                self.assertEqual(status, 200)
                self.assertTrue(data["ok"])
                self.assertEqual(self.state.commands[-1], command.encode() + b"\n")
                if action != "hello":
                    self.assertIsInstance(data["ns"], str)
                    self.assertGreater(int(data["ns"]), 2**53)
                    if action in ("press", "long"):
                        down, up = map(int, data["times_ns"])
                        self.assertEqual(up - down, 200_000_000 if action == "press" else 1_800_000_000)
        self.assertFalse(any(b"wait" in c for c in self.state.commands))

    def test_planned_step_bounds_presets_and_hello(self):
        for n in (1, 50, 100, 200, 400, 800, 2047):
            status, raw, _ = self.request("POST", "/api/step", {"counts": n})
            result = json.loads(raw)
            self.assertEqual(status, 200)
            self.assertEqual(result["step"], n)
            self.assertNotIn("ns", result)
            self.assertEqual(self.state.commands[-1], ("knob step %d\n" % n).encode())
            self.assertEqual(self.client.ask("hello")["knob_step"], n)
        self.assertFalse(any(c.startswith(b"knob +") for c in self.state.commands))

    def test_invalid_json_counts_never_reach_wire(self):
        for value in (True, False, 1.0, 1.5, 0, -1, 2048, "400", None, [], {}):
            self.assertEqual(self.request("POST", "/api/step", {"counts": value})[0], 400)
        for body in ({}, {"counts": 100, "action": "quit"}, {"action": "step"}, {"counts": float("nan")}):
            self.assertEqual(self.request("POST", "/api/step", body)[0], 400)
        self.assertEqual(self.state.commands, [])

    def test_step_origin_and_host_validation_unchanged(self):
        self.assertEqual(self.request("POST", "/api/step", {"counts": 100},
                                     {"Origin": "http://elsewhere.invalid"})[0], 403)
        self.assertEqual(self.request("POST", "/api/step", {"counts": 100},
                                     {"Host": "elsewhere.invalid"})[0], 403)
        self.assertEqual(self.request("GET", "/api/step")[0], 404)
        self.assertEqual(self.state.commands, [])

    def test_step_ack_invalid_and_protocol_errors_not_numeric_time(self):
        for reply in ("ok 800", "ok step=400", "ok step=0", "ok step=2048",
                      "ok step=800 extra"):
            self.state.step_reply = reply
            status, raw, _ = self.request("POST", "/api/step", {"counts": 800})
            self.assertEqual(status, 503)
            self.assertFalse(json.loads(raw)["ok"])
        for reply in ("err busy queue-full", "err not-running", "err unknown-command"):
            self.state.step_reply = reply
            status, raw, _ = self.request("POST", "/api/step", {"counts": 800})
            self.assertEqual(status, 200)
            self.assertEqual(json.loads(raw)["error"], reply[4:])

    def test_controller_modern_over_real_mock_and_http(self):
        self.state.step = 100
        run_controller(self, "http-modern", self.origin)
        self.assertEqual(self.state.step, 250)
        self.assertEqual(self.state.commands.count(b"knob step 250\n"), 1)
        self.assertEqual(self.state.commands.count(b"knob +1\n"), 1)
        self.assertEqual(self.state.commands.count(b"knob -1\n"), 1)

    def test_controller_legacy_positive_negative_over_real_mock_and_http(self):
        self.state.step, self.state.legacy = 100, True
        run_controller(self, "http-legacy", self.origin)
        self.assertEqual(self.state.step, 100)
        self.assertEqual(self.state.commands.count(b"knob +1\n"), 3)
        self.assertEqual(self.state.commands.count(b"knob -1\n"), 3)

    def test_controller_partial_failure_over_real_mock_and_http(self):
        self.state.step, self.state.legacy = 100, True
        self.state.knob_replies = ["ok 9007199254740993", "err busy queue-full"]
        run_controller(self, "http-partial", self.origin)
        self.assertEqual(self.state.commands.count(b"knob +1\n"), 2)

    def test_concurrent_poll_during_held_press(self):
        result = []
        worker = threading.Thread(target=lambda: result.append(
            self.request("POST", "/api/action", {"action": "long"})))
        worker.start()
        self.assertTrue(self.state.hold_started.wait(1))
        try:
            for path in ("/api/time", "/api/frames", "/frame/0.png"):
                status, data, _ = self.request("GET", path)
                self.assertEqual(status, 200)
                self.assertTrue(worker.is_alive(), "poll waited for held press")
            self.assertIn("ns", json.loads(self.request("GET", "/api/time")[1]))
        finally:
            worker.join(4)
        self.assertFalse(worker.is_alive())
        self.assertEqual(result[0][0], 200)

    def test_stopped_and_missing_devices(self):
        self.state.running = False
        self.assertEqual(self.client.ask("press")["error"], "not-running")
        self.assertTrue(self.client.ask("time")["ok"])
        self.state.running = True
        for name, action, reason in (
            ("knob", "knob+1", "no-knob-device"), ("crown", "press", "no-crown-device")):
            setattr(self.state, name, False)
            self.assertTrue(self.client.ask(action)["error"].startswith(reason))
            self.assertIn(name + "=no", self.client.ask("hello")["reply"])

    def test_timeout_and_disconnect(self):
        self.state.silence = True
        with self.assertRaisesRegex(ProtocolError, "timeout"):
            Client(self.endpoint, .05).ask("time")
        self.state.silence = False
        self.state.disconnect = True
        with self.assertRaisesRegex(ProtocolError, "disconnected"):
            self.client.ask("time")

    def test_unavailable_http_status_is_sanitized(self):
        self.http.client = Client("never-created.sock", .05)
        status, body, _ = self.request("GET", "/api/time")
        self.assertEqual(status, 503)
        self.assertEqual(json.loads(body)["error"], "socket unavailable")
        self.assertNotIn(str(Path.home()).encode(), body)

    def test_wire_crlf_limits_badbytes_recovery_and_order(self):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(2)
            s.connect(self.endpoint)
            pairs = [
                (b"time\r\n", b"ok "),
                (b"time" + b" " * 251 + b"\n", b"ok "),  # 255 before LF
                (b"time" + b" " * 250 + b"\r\n", b"ok "),  # 255 incl CR
                (b"time" + b" " * 251 + b"\r\n", b"err line-too-long"),
                (b"x" * 600 + b"\n", b"err line-too-long"),
                (b"time\0\n", b"err bad-byte"),
                (b"knob +1\0junk\n", b"err bad-byte"),
                (b"\xff\n", b"err bad-byte"),
                (b"\n", b"err empty-command"),
                (b"a b c d e\n", b"err too-many-words"),
                (b"wait 1\n", b"err unknown-command"),
                (b"knob +2\n", b"err usage-knob-+1-or--1"),
                (b"crown tap\n", b"err usage-crown-down|up|press|long"),
                (b"fold\n", b"err not-implemented"),
                (b"unfold\n", b"err not-implemented"),
                (b"hello extra\n", b"err unknown-command"),
                (b"time\n", b"ok "),
            ]
            for command, expected in pairs:
                s.sendall(command)
                reply = bytearray()
                while not reply.endswith(b"\n"):
                    reply.extend(s.recv(1))
                self.assertTrue(reply.startswith(expected), (command[:20], reply))
            s.sendall(b"time\nhello\ntime\n")
            stream = s.makefile("rb")
            self.assertTrue(stream.readline().startswith(b"ok "))
            self.assertTrue(stream.readline().startswith(b"ok ours-input"))
            self.assertTrue(stream.readline().startswith(b"ok "))
            stream.close()

    def test_partial_disconnect_does_not_dispatch(self):
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(self.endpoint)
            s.sendall(b"knob +")
        # Probe another client after disconnect. Partial input must not be dispatched.
        self.assertTrue(self.client.ask("time")["ok"])
        self.assertFalse(any(c.startswith(b"knob") for c in self.state.commands))

    def test_reject_fold_and_arbitrary_process_wire_actions(self):
        for action in ("fold", "unfold", "wait", "quit", "snapshot", "replay",
                       "time\nquit", "knob +1", "start", "stop"):
            self.assertEqual(self.request("POST", "/api/action", {"action": action})[0], 400)
        self.assertEqual(self.state.commands, [])

    def test_validation_origin_host_json_and_body(self):
        cases = [
            ({"Origin": "http://elsewhere.invalid"}, {"action": "time"}, 403),
            ({"Host": "elsewhere.invalid"}, {"action": "time"}, 403),
            ({"Sec-Fetch-Site": "cross-site"}, {"action": "time"}, 403),
            ({"Content-Type": "text/plain"}, "{}", 415),
            ({"Content-Type": "application/json"}, "{", 400),
            ({}, {"action": "time", "line": "quit"}, 400),
            ({}, {"action": ["time"]}, 400),
            ({}, {"action": 1}, 400),
            ({"Content-Type": "application/json"}, "x" * 1025, 400),
            ({"Content-Type": "application/json", "Content-Length": "-1"}, "", 400),
        ]
        for headers, body, expected in cases:
            with self.subTest(headers=headers, expected=expected):
                self.assertEqual(self.request("POST", "/api/action", body, headers)[0], expected)
        self.assertEqual(self.state.commands, [])

    def test_missing_origin_rejected(self):
        c = http.client.HTTPConnection("127.0.0.1", self.http.server_port)
        try:
            c.request("POST", "/api/action", '{"action":"time"}',
                      {"Content-Type": "application/json"})
            r = c.getresponse()
            self.assertEqual(r.status, 403)
            r.read()
        finally:
            c.close()

    def test_frame_endpoints_and_traversal(self):
        self.assertEqual(self.request("GET", "/frame/0.png")[0], 200)
        self.assertEqual(self.request("GET", "/frame/1.png?v=1")[0], 200)
        for path in ("/../server.py", "/%2e%2e/server.py", "/frame/../../index.html",
                     "/frame/2.png", "/frames-index.tsv", "/api/start", "/api/stop"):
            self.assertEqual(self.request("GET", path)[0], 404, path)
        for path in ("/frame/0.png?v=../x", "/frame/1.png?path=x"):
            self.assertEqual(self.request("GET", path)[0], 400)
        status, raw, headers = self.request("GET", "/")
        self.assertEqual(status, 200)
        self.assertNotIn("Access-Control-Allow-Origin", headers)
        self.assertIn("frame-ancestors 'none'", headers["Content-Security-Policy"])

    def test_existing_paths_refused_and_preserved(self):
        file = self.folder / "occupied.sock"
        file.write_text("keep")
        with self.assertRaises(ValueError):
            MockServer(str(file))
        self.assertEqual(file.read_text(), "keep")
        link = self.folder / "link.sock"
        link.symlink_to("missing")
        with self.assertRaises(ValueError):
            MockServer(str(link))
        self.assertTrue(link.is_symlink())
        link.unlink()  # Own intentionally broken fixture; do not retain an unhashable link.
        with self.assertRaises(ValueError):
            MockServer(self.endpoint)
        with self.assertRaises(FileExistsError):
            write_fixtures(self.fixtures)

    def test_stale_socket_refused(self):
        path = self.folder.name + "/stale.sock"
        with socket.socket(socket.AF_UNIX) as s:
            s.bind(path)
        before = Path(path).lstat().st_ino
        with self.assertRaises(ValueError):
            MockServer(path)
        self.assertEqual(Path(path).lstat().st_ino, before)
        Path(path).unlink()

    def test_foreign_replacement_preserved_on_close(self):
        p = self.folder.name + "/replacement.sock"
        own = MockServer(p)
        try:
            Path(p).unlink()
            Path(p).write_text("foreign")
        finally:
            own.server_close()
        self.assertEqual(Path(p).read_text(), "foreign")

class FrameTest(unittest.TestCase):
    def setUp(self):
        self.folder = unique_dir("frames")
        self.frame = Frames(self.folder)

    def put(self, name, data):
        (self.folder / name).write_bytes(data)

    def index(self, rows):
        self.put("frames-index.tsv", b"frame\tvirtual_ms\tcs_mask\trows\n" + rows)

    def test_masks_numeric_order_missing_and_unterminated_tail(self):
        self.index(b"9\t90\t3\t280\n100\t1000\t1\t280\n10\t100\t2\t280\n"
                   b"200\t2000\t3\t280\n999\t9990\t3\t280")
        for n, p in ((9, 0), (9, 1), (100, 0), (10, 1), (999, 0), (999, 1)):
            self.put("lcdc-panel-%03d-p%d.png" % (n, p), tiny_png(n % 255))
        # 200 is indexed but missing, 999 exists but index row is incomplete.
        self.assertEqual(self.frame.latest(0)[0]["frame"], 100)
        self.assertEqual(self.frame.latest(1)[0]["frame"], 10)

    def test_window_and_mtime_are_not_display_sources(self):
        self.index(b"1\t0\t3\t220\n2\t1\t1\t220\n")
        self.put("lcdc-panel-001-p0.png", tiny_png(1))
        self.put("lcdc-frame-002-p0.png", tiny_png(2))
        self.put("lcdc-panel-999-p0.png", tiny_png(3))
        os.utime(self.folder / "lcdc-panel-001-p0.png", (1, 1))
        self.assertEqual(self.frame.latest(0)[0]["frame"], 1)
        self.assertIsNone(self.frame.latest(1)[0])

    def test_invalid_rows_and_bounded_reads(self):
        self.index(b"bad\n-1\t0\t3\t280\n1\t0\t7\t280\n"
                   b"2\t-1\t3\t280\n3\t0\t1\t280\n")
        self.put("lcdc-panel-003-p0.png", b"partial PNG")
        self.assertIsNone(self.frame.latest(0)[0])
        with patch.object(frames_module, "MAX_INDEX", 8):
            with self.assertRaisesRegex(ValueError, "bound"):
                self.frame.rows()

    def test_symlinks_cannot_escape_frame_directory(self):
        outside = self.folder.parent / (self.folder.name + "-outside.png")
        outside.write_bytes(tiny_png(3))
        self.index(b"1\t0\t1\t280\n")
        link = self.folder / "lcdc-panel-001-p0.png"
        link.symlink_to("../" + outside.name)
        self.assertIsNone(self.frame.latest(0)[0])
        with self.assertRaises(ValueError):
            self.frame.read("../" + outside.name, 1000)
        link.unlink()  # Own containment-test link, no retained external references.

class PureTest(unittest.TestCase):
    def test_step_ack_and_hello_parsing(self):
        self.assertEqual(encode_command("step", 800), b"knob step 800\n")
        self.assertEqual(parse_reply("step", b"ok step=800\n", 800)["step"], 800)
        for raw in (b"ok 800\n", b"ok step=400\n", b"ok step=true\n", b"ok step=0\n"):
            with self.assertRaises(ProtocolError):
                parse_reply("step", raw, 800)
        for n in (True, 1.0, "1", 0, 2048):
            with self.assertRaises(ValueError):
                validate_counts(n)
        for field, expected in (("knob_step=50", 50), ("knob_step=2047", 2047),
                                ("knob_step=0", None), ("knob_step=x", None),
                                ("knob_step=100 knob_step=200", None), ("", None)):
            raw = ("ok ours-input v1 " + field + " knob=yes\n").encode()
            self.assertEqual(parse_reply("hello", raw)["knob_step"], expected)

    def test_counts_dom_presets_and_angle_note(self):
        html = (SOURCE / "index.html").read_text()
        self.assertEqual(re.findall(r'data-preset="([0-9]+)"', html),
                         ["50", "100", "200", "400", "800"])
        self.assertIn('min="1" max="2047" step="1"', html)
        for text in ("about 120°", "1,200 counts per full turn", "not calibration",
                     "emulator step is global", "no cross-client guarantee"):
            self.assertIn(text, html)

    def test_reply_validation(self):
        self.assertEqual(parse_reply("time", b"ok 9007199254740993\r\n")["ns"],
                         "9007199254740993")
        self.assertEqual(parse_reply("time", b"err not-running\n")["error"], "not-running")
        for raw in (b"ok 1", b"ok x\n", b"ok -1\n", b"ok 1 2\n",
                    b"ok 1\0\n", b"ok \xff\n", b"ok " + b"1" * 1025 + b"\n"):
            with self.assertRaises(ProtocolError):
                parse_reply("time", raw)
        with self.assertRaises(ProtocolError):
            parse_reply("long", b"ok 2 1\n")
        with self.assertRaises(ValueError):
            encode_command("wait")

    def test_nonloopback_bind_refused(self):
        with self.assertRaisesRegex(ValueError, "127.0.0.1"):
            UIHTTPServer(("0.0.0.0", 0), None, None)
        result = subprocess.run([sys.executable, "-I", "-B", str(SOURCE / "server.py"),
                                 "--socket", "unopened.sock", "--frames", str(SCRATCH),
                                 "--host", "0.0.0.0"], capture_output=True, timeout=3)
        self.assertEqual(result.returncode, 2)
        self.assertFalse((SCRATCH / "unopened.sock").exists())

    def test_runner_refuses_source_tree_without_writes(self):
        for root in (SOURCE, SOURCE.parent):
            before = {p.relative_to(root).as_posix() for p in root.rglob("*")}
            result = subprocess.run([sys.executable, "-I", "-B", str(SOURCE / "test_webui.py"),
                                     "--scratch", str(root)], capture_output=True, timeout=3)
            self.assertEqual(result.returncode, 2)
            self.assertIn(b"outside the tool source directory", result.stderr)
            self.assertEqual({p.relative_to(root).as_posix() for p in root.rglob("*")}, before)

    def test_scratch_accepts_alternate_existing_directories(self):
        alternate = unique_dir("alternate-scratch")
        for root in (SCRATCH, alternate, alternate / ".."):
            before = {p.name for p in Path(root).iterdir()}
            self.assertEqual(resolve_scratch(root), Path(root).resolve())
            self.assertEqual({p.name for p in Path(root).iterdir()}, before)

    def test_scratch_rejects_missing_files_and_source_symlink(self):
        folder = unique_dir("scratch-validation")
        missing = folder / "missing"
        plain = folder / "plain.txt"
        plain.write_text("owned fixture")
        for root in (missing, plain):
            with self.assertRaisesRegex(ValueError, "existing directory"):
                resolve_scratch(root)
            result = subprocess.run([sys.executable, "-I", "-B", str(SOURCE / "test_webui.py"),
                                     "--scratch", str(root)], capture_output=True, timeout=3)
            self.assertEqual(result.returncode, 2)
        self.assertFalse(missing.exists())
        self.assertEqual(plain.read_text(), "owned fixture")
        escape = folder / "escape"
        escape.symlink_to(SOURCE, target_is_directory=True)
        try:
            with self.assertRaisesRegex(ValueError, "outside the tool source directory"):
                resolve_scratch(escape)
        finally:
            escape.unlink()  # Only this test's newly created link.

    def test_python_source_syntax(self):
        for p in SOURCE.glob("*.py"):
            ast.parse(p.read_text(), filename=p.name)

    def test_html_dom_consistency_and_disabled_fold(self):
        class Parser(HTMLParser):
            def __init__(self):
                super().__init__()
                self.ids, self.actions, self.scripts = {}, [], []
                self.in_script = False
            def handle_starttag(self, tag, attrs):
                attrs = dict(attrs)
                if "id" in attrs:
                    assert attrs["id"] not in self.ids
                    self.ids[attrs["id"]] = (tag, attrs)
                if "data-action" in attrs:
                    self.actions.append(attrs["data-action"])
                if tag == "script":
                    assert "src" not in attrs
                    self.in_script = True
                assert not any(k in ("href", "src") and v and
                               v.startswith(("http:", "https:", "//"))
                               for k, v in attrs.items())
            def handle_endtag(self, tag):
                if tag == "script":
                    self.in_script = False
            def handle_data(self, value):
                if self.in_script:
                    self.scripts.append(value)
        html = (SOURCE / "index.html").read_text()
        parser = Parser()
        parser.feed(html)
        self.assertEqual(set(parser.actions), set(ACTIONS) - {"time", "hello"})
        for name in ("fold", "unfold"):
            self.assertIn("disabled", parser.ids[name][1])
        js = "".join(parser.scripts)
        for name in re.findall(r'byId\("([a-z-]+)"\)', js):
            if name.endswith("-"):
                continue
            self.assertIn(name, parser.ids)
        self.assertIn("BigInt(ns)", js)
        self.assertNotIn("Number(", js)
        self.assertIn("logLines.length > 80", js)
        self.assertNotIn("innerHTML", js)
        self.assertNotIn("wait", json.dumps(ACTIONS))
        self.assertIn("timePending", js)
        self.assertIn("framesPending", js)

    def test_javascript_syntax_if_node_preinstalled(self):
        node = shutil.which("node")
        if not node:
            self.skipTest("Node not installed; JS syntax check unavailable")
        html = (SOURCE / "index.html").read_text()
        js = html.split("<script>", 1)[1].split("</script>", 1)[0]
        result = subprocess.run([node, "--check"], input=js, text=True,
                                capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_real_browser_not_exercised(self):
        self.skipTest("No real browser automation run; DOM/JS checks are not browser proof")

class JSControllerTest(unittest.TestCase):
    def test_storage_corruption_blocked_storage_angles(self):
        run_controller(self, "storage")

    def test_modern_presets_hello_sync_validated_ack(self):
        run_controller(self, "modern")

    def test_legacy_known_step_directions_repeats_cannot_reduce(self):
        run_controller(self, "legacy")

    def test_nonlegacy_errors_invalid_ack_and_no_retry(self):
        run_controller(self, "failures")

    def test_partial_counts_uncertainty_and_no_retry(self):
        run_controller(self, "partial")

    def test_rapid_changes_reconnect_and_queued_click_order(self):
        run_controller(self, "ordering")

    def test_started_legacy_batch_serializes_later_step(self):
        run_controller(self, "batch_order")

class CliTest(unittest.TestCase):
    def test_long_absolute_paths_and_owned_process_cleanup(self):
        directory = unique_dir("long-cli")
        parent = directory / ("x" * 70)
        parent.mkdir()
        endpoint = parent / "mock.sock"
        fixtures = directory / "mock-frames"
        self.assertGreater(len(os.fsencode(endpoint)), 104)
        processes = []
        def start(script, args):
            process = subprocess.Popen([sys.executable, "-I", "-B", str(SOURCE / script)] + args,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            processes.append(process)
            ready, _, _ = select.select([process.stdout], [], [], 4)
            self.assertTrue(ready, "startup timed out")
            line = process.stdout.readline()
            self.assertTrue(line, "startup exited")
            return process, line
        try:
            mock, banner = start("mock_qb.py", ["--socket", str(endpoint), "--frames", str(fixtures)])
            self.assertIn("Mock QB ready", banner)
            server, banner = start("server.py", ["--socket", str(endpoint),
                                    "--frames", str(fixtures), "--port", "0"])
            port = int(re.search(r"127\.0\.0\.1:(\d+)", banner).group(1))
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            try:
                c.request("GET", "/api/time")
                r = c.getresponse()
                self.assertEqual(r.status, 200)
                self.assertTrue(json.loads(r.read())["ok"])
            finally:
                c.close()
        finally:
            for p in reversed(processes):
                if p.poll() is None:
                    p.send_signal(signal.SIGINT)
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=3)
                    self.fail("own child needed forced cleanup")
                finally:
                    p.stdout.close()
            self.assertTrue(all(p.poll() is not None for p in processes))
        self.assertFalse(endpoint.exists())

def main():
    global SCRATCH
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scratch", required=True,
                        help="existing test artifacts directory outside the tool source directory")
    args = parser.parse_args()
    try:
        root = resolve_scratch(args.scratch)
    except ValueError as error:
        parser.error(str(error))
    SCRATCH = root / ("run-" + uuid.uuid4().hex[:10])
    try:
        SCRATCH.mkdir()
    except OSError:
        parser.error("cannot create test artifacts in scratch directory")
    # Only startup chdir, before any test threads.
    os.chdir(SCRATCH)
    stream = io.StringIO()
    result = unittest.TextTestRunner(stream=stream, verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__]))
    # Output has the home directory replaced by ~.
    output = stream.getvalue().replace(str(Path.home()), "~")
    print(output, end="")
    print("Mock-only; no QEMU or device proof.")
    print("All owned HTTP/mock threads and CLI children joined; fixtures retained in assigned scratch.")
    return 0 if result.wasSuccessful() else 1

if __name__ == "__main__":
    raise SystemExit(main())
