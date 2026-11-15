<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (C) 2026 the io-qemu authors -->
# Local web UI

Host-only Python 3 standard library backend and one self-contained HTML page.
No dependencies, remote assets, wildcard CORS, emulator lifecycle endpoints or device I/O.
The backend binds **127.0.0.1 only**, including when a host argument is attempted.
Socket and frame directory are explicit CLI arguments: there is no discovery, environment
fallback or default real-emulator socket.

## Mock-only run

Run these commands from the directory that contains `tools/webui/`. Use a new runtime
name for each run; the mock refuses an existing socket path and existing frame directory.
All synthetic data stays in a scratch directory you choose.

First console:

```sh
mkdir -p scratch/webui-demo
python3 -I -B tools/webui/mock_qb.py --socket scratch/webui-demo/demo.sock --frames scratch/webui-demo/demo-frames
```

Second console, after the mock says ready:

```sh
python3 -I -B tools/webui/server.py --socket scratch/webui-demo/demo.sock --frames scratch/webui-demo/demo-frames
```

Open `http://127.0.0.1:8765/` locally. Stop each own console with **Ctrl-C**.
There is deliberately no stop button for either server or emulator. The mock removes
only the exact socket inode it created; it never replaces even a stale existing socket.
Its tiny 2×2 grayscale PNGs are synthetic test data, not firmware frames. The mock clock
is wall-derived synthetic nanoseconds beginning above JS's exact Number range.

The scratch parent must exist (the test runner does not create it; see the end of this file). For another run,
choose another socket and frame-directory basename. Both programs resolve CLI paths,
then change working directory **once at startup, before threads**, to the socket parent.
They connect/bind by short basename, supporting long absolute directory paths on macOS
without per-request process-global chdir races. A socket basename above 100 bytes is refused.

The mock defaults to the **planned** setter behavior. To exercise an older binary's
fixed-step compatibility, add `--legacy --step 100` to the mock command, using another
new socket/frame-directory pair. This never selects or discovers a real emulator.

## Counts per click

The browser offers integer **1–2047** counts plus **50 / 100 / 200 / 400 / 800**
presets. Default: **400**. localStorage saves the desired value per browser, not on
the backend. Blocked storage and malformed saved values fall back safely with a
visible note.

Angle estimate: **counts × 360 / 1200**; **400 counts is about 120°**. The 1,200
counts per full turn is an assumption that depends on the knob hardware, not a
calibration. Neither this display nor the mock tests are device proof.

The only new setting endpoint is same-origin JSON `POST /api/step {"counts":N}`.
It sends the **planned** `knob step N`, expecting exactly `ok step=N`. The
acknowledgement is validated against the requested integer; it is never virtual time.
On connection, hello's valid `knob_step` is read and the setter is sent if different
from this browser's preference. A hello match avoids the setter but is displayed as
a reported value, not a validated setter acknowledgement.

Only **`err usage-knob-...` in response to a valid setter** enables legacy mode.
There the UI repeats existing signed `knob +1` or `knob -1` commands using the
**known hello fixed step**, not a guessed 400:
`max(1, floor(desired / fixed + 0.5))` repeats. It visibly discloses desired,
repeat count, actual count estimate and approximate angle. For example, desired 250
with fixed 100 means three clicks, approximately 300 counts/about 90°; desired 50
with fixed 100 still means one 100-count click/about 30° and **cannot reduce** the
single click. Unknown fixed step blocks fallback input without inventing counts.
No new raw-count/`knob +N` protocol is implemented here. Repeats are finite, at most
2047, without a silent cap or count drop.

Busy, not-running, unknown-command, disconnect, timeout and invalid acknowledgement
are **not legacy detection** and are not automatically retried. A failed sync blocks
queued knob clicks until an explicit reconnect or valid preference change. A failed
repeat batch stops immediately, shows acknowledged/attempted counts, and marks a
timeout/disconnect's last attempt uncertain; completed clicks are never resent.
A queued user click is a distinct new action, not a replay of a failed batch.

Browser setting/reconnect/knob operations share one serialized queue. Revisions discard
obsolete queued changes and prevent stale acknowledgements being presented as the
latest setting; a click queued behind changes uses the latest synchronized preference.
A repeat batch already started keeps its snapshot and finishes before a later setting.
Crown inputs and time/frame polling remain independent. The backend serializes each
hello/setting/knob wire operation without holding any global browser preference.
The **actual emulator step is global**, and another client can change it between
commands. Counts/angle estimates use this client's latest hello/ack and have **no
cross-client guarantee**.

## Checks

```sh
mkdir -p scratch/webui-tests
python3 -I -B tools/webui/test_webui.py --scratch scratch/webui-tests
```

Tests use new uniquely named subdirectories under the explicit scratch root. They run
real UNIX mock sockets and HTTP loopback servers, with their own threads/processes and
bounded cleanup. No emulator binary is opened or executed. Fixture files intentionally
remain under scratch for inspection. The tests check DOM consistency with Python's HTML
parser; if Node is installed, they also parse the embedded JavaScript and execute its
real counts controller against simulated transports and real loopback HTTP/mock sockets,
including legacy partial failures and ordering races. A real browser render/interaction
check is separate and is not implied by these tests.
The runner accepts any explicitly supplied, existing directory that is not the tool's own
source directory (or one of its parents). Create it first; the runner does not create a
missing root. It creates only a uniquely named `run-*` child. It rejects files, missing
paths, and symlinks that resolve into the source directory.

## Design and protocol notes

- The wire protocol is the emulator's input-control socket (line commands, one
  connection per command).
- `qb_protocol.py` owns wire commands, replies, errors, bounds and the mock command
  interpreter. Changing the protocol should not require changing browser command strings.
- Browser actions are allowlisted: hello, time, knob ±1, crown press/long/down/up.
  Fold/unfold buttons are hidden (the emulator has no fold sensor model) **and rejected by the HTTP action endpoint**.
  The only additional setting is planned knob step 1–2047 via /api/step.
  There is no arbitrary raw-line browser action, quit, process control, snapshot or replay.
- One socket connection per command means a held press blocks only its own request.
  Threaded HTTP plus independent time/frame polls remain usable during a long press.
  The timeout (default 8 wall seconds, configurable 0.05–120) is a client bound, not a
  guest-time guarantee. A timeout/disconnect does **not** undo an already queued input;
  do not automatically retry a failed press.
- The wire limit is **255 bytes before LF, including CR**. CRLF counts its CR.
  Replies use bounded byte reads and a whole-command wall-clock deadline; `err`,
  not-running, timeout and disconnect are shown explicitly. Nanoseconds are JSON integer
  **strings**, formatted with browser BigInt, never coerced through Number.
- The reply log retains at most 80 entries. Pending time/frame requests do not pile up.
  JSON POSTs require exact loopback Host and same Origin. Fixed frame endpoints never
  accept arbitrary paths; index and PNG reads have bounds and reject symlink escapes.
- Panel display reads only the explicit frames directory. Its source normally comes
  from **OURS_LCDC_OUT**, but this UI never reads that environment variable. It ignores
  unterminated index tails, uses numeric frame IDs and each panel's cs_mask bit, and
  selects the highest indexed persistent `lcdc-panel-N-p0/p1.png` whose file is present
  with PNG signature/trailer. Missing files are skipped independently per panel.
  It never chooses by mtime and never displays rows-window PNGs. It trusts the producer's
  completed-index publication contract; it does not implement a full PNG decoder.
- `wait` is an **inputctl client command**, not a wire command: any waiting must poll
  time; this UI sends no wait line.
- This scaffold neither exercises nor validates emulator replay, timing, snapshots,
  guest boot or actual menu drawing.
- Mock limitations: sequential per-client parsing and independent clients, synthetic
  held-press replies, missing-device/not-running/error cases. It does not model a guest,
  event-queue saturation, eight-client/pipeline admission or icount scheduling.
  Passing mock tests is **not guest/device proof**. No QEMU is started by these tests.
