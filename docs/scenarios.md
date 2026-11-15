<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Scenarios: "when this happens, do that input"

A scenario file drives the knob and the crown from events of the machine instead of from fixed times. It says, for example, "when the display has
started its 5th frame, turn the knob one click", or "when this register is written, hold the crown for 1.2 seconds". Because the steps wait for
events and not for a clock, the same file keeps working when the guest boots faster or slower, and a delay inserted before the first step shifts
everything after it by the same amount.

The file is yours. Every address, pin number and time in it comes from you; nothing in the emulator names a firmware, a release or a register of
one. To find the events your firmware makes, run it once with the logs described in the other docs and read them.

## Running

```text
OURS_SCENARIO=path/to/scenario.txt  qemu-system-arm -machine miband-best1700 ... -icount shift=3,align=off,sleep=off
```

- The scenario is read when the machine starts. A file that does not parse stops the start with `line <n>: <reason>`; nothing is half-applied.
- Knob actions need the knob device (`OURS_KNOB=1`) and crown actions need a crown button device (`-device miband-gpio-button,...,pin=1,...`). An
  action that needs a device the machine does not have is skipped and logged (`scn <id>: action <n> skipped`); the scenario goes on.
- With `-icount` the scenario is looked at once per round of the CPU loop and arms no timer of its own, like the input socket's default carrier.
  Without `-icount` (or with `OURS_INPUT_TICK_MS=<n>`) it is looked at every tick. Either way a step can start its actions up to one round (or tick)
  after its event; see H79.
- It can run together with the input socket (`OURS_INPUT_SOCK`); both feed the same queue. It cannot run with `OURS_INPUT_REPLAY` or `OURS_S4`
  (a scenario run is a full boot).
- The press log (`OURS_INPUT_LOG`; default `<scenario file>.log` when there is no socket) records every applied event, as for the socket, plus comment
  lines `# scn <id> fired by <trigger> at virtual <ns> ns, round <r>` and `# scn <id> done at ...`. The press log of a scenario run can be replayed with
  `OURS_INPUT_REPLAY`.
- The older absolute-time scripts (`OURS_KNOB_SCRIPT`, `OURS_CROWN_SCRIPT`) still work. They are the deprecated way; a scenario with `time` triggers
  does the same.

## The file

Text, one statement per line, `#` starts a comment, words are separated by spaces or tabs, keywords are lowercase. The first statement is
`ours-scenario v1`. A step looks like this:

```text
step <id> [after <id>] when <trigger> [clauses] do <action> [; <action> ...]
```

`<id>` is 1 to 23 characters of `a-z 0-9 _ -` and is unique (not `do`, `when` or `after`). At most 64 steps, at most 16 actions per step, at most 511
characters per line, at most 64 KiB per file.

### When a step is watching, and when it fires

A step without `after` starts watching when the scenario starts. A step with `after <id>` starts watching when the step it names has **finished**: all
its actions have been handed out and its last `wait` is over. A step fires once, on the first event that matches its trigger while it is watching. Its
actions then run in order, starting `delay` after the trigger; `wait` pauses between actions.

### Triggers

| Trigger | Fires when |
|---|---|
| `frame <n>` | the LCDC starts its n-th frame (1-based; the LCDC's own counter, which keeps counting past the picture cap). If the step starts watching after frame n has passed, it fires on the next frame and the log says `late`. |
| `frames <n>` | n frames have started since the step started watching. |
| `time <ms>` | virtual time reaches ms (0 to 86400000). |
| `elapsed <ms>` | ms of virtual time have passed since the step started watching. |
| `gpio <pin> <in\|out> <high\|low\|rise\|fall> [block <0\|1>] [count <n>]` | the GPIO line is at the level (`high`, `low`) or changes (`rise`, `fall`; the n-th change with `count`). `in` is the line as the board drives it into the chip (the crown button, the knob interrupt); `out` is the line as the chip drives it (the guest's own register writes). `block 0` (default) is the main controller, `block 1` the second controller, which exists only with `OURS_IMU` and `OURS_IMU_SAMPLES` set on a machine with `bth-real-boot=on`; a step that names `block 1` when it does not exist stops the start with an error. Pins 0 to 95. |
| `bus <rd\|wr\|rw> <addr> [len <n>] [core <n>] [value <v> [mask <m>]] [count <n>]` | a CPU load (`rd`), store (`wr`) or either (`rw`) touches the window `addr` to `addr + len - 1` (default length 1, at most 65536). `core` limits it to one CPU (its index, 0 to 15). `value` needs the access to start at `addr` and compares the accessed bytes with `v` under `mask`. `count` fires on the n-th match. Addresses and values are decimal or `0x` hex. |

Clause for every trigger: `delay <ms>` starts the actions that long after the trigger (0 to 86400000).

### Actions

| Action | Meaning |
|---|---|
| `knob +1`, `knob -1` | one click of the current knob step (the same command as on the input socket) |
| `knob +<n>`, `knob -<n>` | n counts (2 to 16376) as one gesture |
| `counts +<n>`, `counts -<n>` | exactly n counts (1 to 16376) as one gesture |
| `rotate <degrees>` | physical rotation: round(degrees x counts-per-degree) counts as one gesture. Needs `set counts-per-degree <decimal>` before the first step (0.001 to 100000, up to 3 decimals). There is no default: the number belongs to your knob. |
| `knob step <n>` | change the counts per click (1 to 2047) |
| `crown down`, `crown up` | one edge |
| `crown press`, `crown long` | down now, up after the tap or long-press time (`OURS_INPUT_TAP_MS`, `OURS_INPUT_LONG_MS`) |
| `crown hold <ms>` | down now, up after ms (1 to 20000) |
| `wait <ms>` | the next action starts ms after the previous one started (1 to 600000) |

### Example

The addresses below are made up. They mean nothing in this machine.

```scenario
ours-scenario v1
# Comments start with a hash.
set counts-per-degree 3.33

step first-frame when frame 5 do knob +1
step open-menu after first-frame when frames 3 delay 250 do crown press ; wait 600 ; rotate 90
step wait-line after open-menu when gpio 12 out fall count 2 do counts +1 ; wait 300 ; knob step 200
step on-reg after wait-line when bus wr 0x00ab4000 len 4 value 0x1 mask 0xff core 0 do crown hold 1200
step settle after on-reg when elapsed 2000 do knob -3 ; wait 500 ; crown long
step by-time when time 60000 do crown down ; wait 1500 ; crown up
```

`tests/ours/run-scn-test.sh` parses this very block, so the example cannot drift from the parser.

## What the events are, exactly

Each item is a property of this emulator and not of real hardware. They are numbered like the other harness assumptions.

- **H79 (when actions are applied).** Actions are handed to the input queue when the engine is looked at: once per CPU round (or per tick). A trigger
  that fires on a frame, a GPIO change or a bus access starts its timeline at the virtual time of that event; a `time` or `elapsed` trigger starts it at
  its nominal time even if the engine is looked at later. An action whose time has already passed is applied at the first round after. A real finger has
  no round.
- **H80 (bus accesses).** Only CPU loads and stores to device (memory-mapped I/O) regions are seen. RAM accesses, instruction fetches and accesses by
  other bus masters such as DMA engines are not. A store that the emulator drops before it reaches the device (the NVIC cache-maintenance registers are write-ignored) never reaches the trigger, so a `bus wr` on such an address never fires; `bus rd` is not affected. The event is raised after the device has handled the access. A wide or unaligned access is split into
  aligned pieces of 1, 2, 4 or 8 bytes and each piece is one event. The address is the physical address in the view of the CPU that issued it. The
  `value` filter assumes a little-endian guest. The hook is one pointer test per device access, and only a scenario with a bus trigger sets it; it adds no
  guest instructions.
- **H81 (GPIO levels).** `in` is what the board model drives into a pin; `out` is what the controller presents after the guest writes a register of that
  bank (the model recomputes all 32 lines of the bank). Output lines start high (the model pulls undriven lines high); input lines start unknown. The
  first report of a line only records its level; it is not an edge. A `high` or `low` trigger fires when it starts watching if the line is already known
  to be at that level, otherwise on the next report of that level.
- **H82 (frames).** "Frame n" is the n-th write of 1 to the LCDC frame-start register. The event comes after the frame's picture handling and before the
  frame-done timer. The fixed frame-done delay (`OURS_LCDC_FRAME_US`) is unchanged. How a real panel scans out is not modelled.
- **H83 (finishing).** A step finishes when all its actions have been handed out and its last `wait` is over, and its followers start watching at that
  nominal time. The engine learns of a finish when it is looked at or when the next event arrives, so an event that falls between the nominal finish and
  that moment is not seen by the followers.
- **H84 (what a scenario input is not).** A scenario action is a script action: no press stretching, no auto-release, no fifth-press drop (those belong
  to the interactive window). The knob sensor model keeps 16 samples; a sample it drops is written to the press log as a comment, as for the socket. The
  pending queue holds 64 events; an action that does not fit waits and delays every later action. `rotate` is only the arithmetic above; how many counts
  a real turn makes is yours to say.

## Checking it

`tests/ours/run-scn-test.sh` builds the parser and the trigger engine with address and undefined-behaviour checking and runs: the engine against
synthetic events (no guest), the error messages of the parser, deletion and replacement of every word of the example above, and 30000 byte-level
mutations of it.
