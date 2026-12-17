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
| `chip-reset` | a warm reset of the chip that changes nothing first, the same as an entry `<ms>:0` of `OURS_CHIP_RESET_INJECT` (H90 below); needs `OURS_CHIP_RESET=1`, otherwise skipped and logged; dropped and logged when a reset is already pending |
| `chip-reset bits <v>` | the same, with v (decimal or `0x` hex, at most 32 bits) ORed into the application core's boot-mode word first and then the bits of `chip_reset.inject_clear` cleared (v = 0 changes nothing) |
| `chip-reset zero` | the same, with the boot-mode word of every core set to 0 after the reset |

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

## Machine switches a scenario can run with

The switches of the README sections "Chip reset, second boot image, extra DMA instance, NOR remap", "GPU detectors",
"GPU source origin", "GPU pictures of a newer release" and "Microphone chip, held GPIO pin, Bluetooth controller fixes",
and the newer switches of the virtual central (`docs/central.md`), are harness assumptions too.
Each switch is off unless set, with these exceptions, which are model changes and on by default: the GPU source origin (on
unless `OURS_GPU_SRC_ORIGIN=0`); the GPU picture rules H96 to H99, which have no switch; the restore pulse that keeps the
controller's timers (H108; `OURS_BTC_RESTORE_DROPS_TIMERS` brings the old behaviour back); and H104, H107 and H114 to H118,
which have no switch (H115 to H118 act only while the virtual central runs). With every switch unset, nothing else below
happens. Neither the scenario engine nor the frame counter has a
reset hook, so the virtual clock, the frame numbers and the steps of a scenario carry on through a reset that `OURS_CHIP_RESET`
keeps; a `time` trigger keeps counting from the start of the run.

- **H86 (chip reset, `OURS_CHIP_RESET=1`).** The trigger is inferred, not read from hardware: the first write that sets bit 14
  of the reset-set word (offset 0xc8) of the application core's always-on clock unit requests one system reset. Writes of that
  bit before the reset has run are counted, not requested again. Kept across that reset (a guess; the device's behaviour is not
  established): the whole boot-mode word (offset 0x38) of every core's always-on clock unit, all RAM, NOR and NAND contents, the
  virtual clock and the PMU calendar. With `secure-boot=on` the `-kernel` image is a QEMU ROM blob that QEMU's loader writes
  again at every system reset; for a kept reset the emulator copies the application flash aside first and writes it back after
  the loader, so what the guest programmed survives. Reset as at start: everything else, including the PMU register file (its
  connected devices stay) and the boot vectors. A reset the trap did not request (QMP `system_reset`, for example) takes the
  old path and clears the boot-mode word too.
- **H87 (second boot image, same switch).** A guess, not read from hardware: while bit 5 (the mode bit a first image can
  leave set) of system-control register 0x8c is set, bit 7 reads 1, as if the hardware reported that mode in effect. Writes of
  the two key values 0xcafe and 0x5fee to register 0 of a PMU chip select are not stored, so register 0 keeps the chip identity
  that a guest reads at boot; nothing else is done with them.
- **H88 (third DMA instance, `OURS_DMA2=1`).** A third instance of the general DMA controller on the application core: same
  registers, six channels, the NAND port handled as on the first instance. Its base address and interrupt line come from the
  profile keys `dma2.base` and `dma2.irq` (`docs/fwprofile.md`). Its secure attribute is taken to follow the first
  controller's (a guess).
- **H89 (NOR remap windows, `OURS_FLASH_REMAP=1`).** Four windows of the application core's NOR controller: window start at
  +0x70, end (inclusive) at +0x80 and target at +0x90, four bytes apart for each window, and enable bits at +0xb0 (bit 0 for
  remapping, bit 1 + n for window n). The effect is a guess: while a window is enabled, and start, end + 1 and target are
  4 KiB aligned and inside the flash, reads and fetches of [start, end] through the cached and the non-cached flash view
  return the bytes at target + (offset - start); programming and erase through the command path are not remapped; a change
  takes effect at the register write and a reset of the controller clears it. A remap that a boot ROM would set up before
  the guest runs is not part of H89; the preset H91 below sets one up from your profile values.
- **H90 (reset injection, `OURS_CHIP_RESET_INJECT`, needs `OURS_CHIP_RESET=1`).** Not something a guest does: at each listed
  virtual time (or when a scenario step runs the action `chip-reset`) the emulator takes the H86 reset as if the guest had
  asked for it. The guest's own steps before a reset (whatever it writes or saves first) do not happen. A `bits` entry ORs
  its bits into the boot-mode word of the application core and then clears the bits of the profile key
  `chip_reset.inject_clear` (none without it); with bits 0, as with plain `chip-reset`, nothing is changed first (neither the OR
  nor the clear); a `z` entry, or `chip-reset zero`, sets the boot-mode word of every core to 0
  after the reset. RAM, NOR, NAND and the clock are kept as for every H86 reset: this is not a power loss. A flash command
  still in progress at that moment ends the way the flash controller's reset ends it. A reset that comes due while another
  is pending is dropped and logged. Example of a step: `step again after first when elapsed 4000 do chip-reset bits 0x10`.
- **H91 (boot remap preset, `OURS_BOOT_REMAP=1`, needs `OURS_FLASH_REMAP=1`).** A stand-in for a boot ROM or loader that turns a
  remap window on before the guest runs; nothing of it is read from one. After every system reset (the first boot, each H86
  reset and a QMP `system_reset` alike), once every reset handler has run (QEMU's loader and the H86 NOR restore included),
  window 0 of the H89 model is programmed with `boot_remap.start`, `boot_remap.end` and `boot_remap.target` and enabled (bits 0
  and 1 at +0xb0), exactly as a guest write would do it, so the guest can read, change or switch it off. With
  `boot_remap.if_offset` and `boot_remap.if_value` it is done only when the little-endian 32-bit NOR word at that flash offset
  holds that value at that moment. The CPU reset handlers have already run, so what they read from the flash at reset is read
  without the window. Which window, where and under which condition are your values (`docs/fwprofile.md`).
- **H92 (GPU junk detector, `OURS_GPUDET_JUNK=<addr>:<len>`).** Assumes that a byte still holding the noise written
  after the previous submission is a byte the guest did not write, and that a run of such reads (default 8) cannot happen
  by chance with real data. It writes the window, so the guest must not read it back with the CPU. Not covered: command
  buffer fetches, reads outside the window, a row overread shorter than the run length, and the asynchronous submit
  path.
- **H93 (GPU stale-data detector, `OURS_GPUDET_STALE=<addr>:<len>`).** A content model of one write-back cache that never
  evicts: only the chosen core's cache operations are followed, and a clean to the point of unification (DCCMVAU) counts
  as a clean to memory; a set/way clean is taken as cleaning every line of the window (it can miss stale data, not
  invent it), and a set/way invalidate (DCISW) as invalidating every line, so a guest that invalidates only some sets
  or ways gets `inval-drop` flags for lines real hardware would have kept; the model does not know which alias the CPU wrote
  through, so a CPU or DMA write through another alias of the window looks like a write to the cacheable one. Which
  alias is cacheable on real hardware is your choice of window, not something this emulator knows.
- **GPU source origin (`OURS_GPU_SRC_ORIGIN`, on unless set to 0).** State 0xa2d is read as the texel origin of the
  0xa2f-sized source rectangle inside the image at 0xa29, as the open VGLite driver uses it. Two parts are inferred, not
  documented: the origin is added in texel space (so an odd x origin of a 4-bit format keeps its nibble), and the edge of
  the source (border colour, PAD clamp, filter taps) is the rectangle's edge, not the image's. `OURS_GPU_SRC_ORIGIN=0`
  restores the old model, which ignores 0xa2d.
- **H96 (translucent ramp strip, always on).** A BGRA8888 path pattern sampled with PAD (source format 0x01011107) is
  painted when its sampled row is opaque, or when every texel of the row has colour bytes 0 (black, any alpha). Then
  straight and premultiplied storage give the same pixels, also between two taps, so no storage rule has to be assumed. A
  row that mixes translucent texels with coloured ones stays unrendered. Not compared with the hardware.
- **H97 (A8 recolour, always on).** Paint mode 0xe101 (image mode 6, RECOLOR, with SRC_OVER) on an A8 point source
  (0x01000102) is painted with the model's own A8 rule for mode 0xa101: texel times the pen colour, then the pen alpha
  scales the colour, so premultiplied pen times texel alpha, SRC_OVER. The mode's name is from the open VGLite driver; the
  pixel formula is not published and is assumed. Any other source with mode 6 stays unrendered. Not compared with the
  hardware.
- **H98 (LINEAR sampling of pictures, always on).** The LINEAR filter on a two-dimensional picture (0x01010700 INDEX4,
  0x01010107 BGRA8888) is two taps along x in the row that holds v, on all four channels; a palette index is looked up
  before the taps are mixed; a tap outside the picture takes the border colour (state 0xa27). This follows the open
  driver, which moves the x coordinate of a LINEAR blit by half a texel and leaves y as for POINT. What the chip does with
  the rows is not documented and not compared with the hardware. Only with paint mode 0xa101; other modes, other filters
  and a coloured border stay unrendered. 0x01010105 keeps its older BILINEAR stand-in (H15).
- **H99 (alpha rule of those pictures, always on).** 0x01010700 is straight like 0x01000700: texel times pen after the
  filter, then colour times the final alpha, then SRC_OVER. 0x01000107 and 0x01010107 are taken to hold colour already
  scaled by alpha: the pen alpha scales colour and alpha once, then SRC_OVER; at pen alpha 0xff the texel is painted as
  stored, as the model always did for 0x01000107. With this rule an icon and a label drawn into one layer and faded
  together both come out at the pen alpha. Against it: the open driver documents its normal blend as non-premultiplied,
  and sets bit 24 of state 0xa25 for a source not marked as premultiplied. If the chip acts on that bit alone, it scales
  these colours twice and shows thinner edges than this model. Not compared with the hardware.
- **H100 (audio chip registers, `OURS_CODEC=1`).** The chip at 0x50300000 is one block of 0x8000 bytes, seen by all three
  cores. Every register is 0 after a machine reset and reads back what was written; the chip sets or clears no bit by
  itself and raises no interrupt. The size is assumed: it covers the registers up to +0x7f8 and two tables at +0x4400 and
  +0x5400. Accesses elsewhere are logged (the first 8). The chip's state is not in a snapshot, so a run that touched it
  refuses to save one.
- **H101 (sample pace, `OURS_CODEC=1`).** Sample n of capture block 2 is ready n / (rate x channels) seconds of virtual
  time after the microphone went on (+0x700 bits 0 and 20). The DMA model moves a block in one piece, so the block is handed
  over when its last sample is ready; on real hardware the DMA address moves on sample by sample. Samples nobody takes are
  lost, but only what lies above the 64-sample FIFO (the FIFO size is assumed). Writing the FIFO-reset bits (+0x704 bits 0 to 7) starts the count
  again. Not compared with the hardware.
- **H102 (sample format, `OURS_CODEC=1`).** Channels: the number of bits set in +0x700 bits 1 to 8. Width from +0x744 bits
  0 to 2 (1 = 16, 2 = 24, 4 = 32 bit). Rate = base / divider: the divider code in +0x7b0 bits 25 to 27 reads as 2, 3, 4,
  6, 8, none, none, 1. With the resampler on (+0x7c0 bit 20), +0x7d0 holds 24000000/q as a 2.30 fixed-point number and the
  base is assumed to be q/256; otherwise the base is 96000. A code with no divider, or any computed rate outside 7000 to 400000 Hz, gives 16000, and the log says
  the rate is assumed.
- **H103 (samples, `OURS_CODEC=1`, `OURS_MIC_FILE`).** Without a file every sample is 0. A file's samples go to all channels
  alike, because the channel order is not known; file time starts when the microphone goes on, and after the file's end
  comes silence.
- **H104 (second Bluetooth core DMA, on, no switch).** The Bluetooth core's second DMA has six channels; the model had four.
  The two added channels have no time-stamp capture input.
- H105 is not used in this tree.
- **H106 (held GPIO pin, `OURS_GPIO_HOLD`).** The pin is driven as a board would drive it, and a reset keeps the level. On
  the board this tree models, pin 84 appears to be the charger detect: undriven it reads 0, which a guest takes as "plugged
  in", and 1 means nothing is plugged in. That reading comes from how a guest reacts, not from a schematic.
- **H107 (receive slot after a reset, on, no switch).** A system reset sets the virtual radio's receive slot back to
  descriptor 0, because the restarted controller sets its receive ring up from the start. Earlier versions kept the slot
  number.
- **H108 (restore pulse keeps timers, on unless `OURS_BTC_RESTORE_DROPS_TIMERS` is set).** The controller's +0xd00 restore
  pulse leaves programmed timestamp targets (+0x0e8 to +0x0fc) armed; they are armed again once the clock correction ends.
  No chip document says what the pulse does to them; a guest that writes its saved targets back before the pulse and never
  after needs them kept. `OURS_BTC_RESTORE_DROPS_TIMERS` (any value other than empty or 0) erases them instead, as earlier
  versions did. The test switch `OURS_BTC_ADV_CMD_DELAY_MS` holds the first advertising-enable command of every start in
  the mailbox to the controller; it is not something a guest does. Not compared with the hardware.
- **H109 (AMS and ANCS server, `OURS_AIR_AMS=1`).** The central answers the glasses' GATT client from its own small server:
  the GATT service at handles 0x0001 to 0x0004 (Service Changed), ANCS at 0x0020 to 0x0028 and AMS at 0x002f to 0x0037.
  Apple's specifications give the UUIDs, the formats and the error codes; everything they leave open is a model choice and
  marked so in the code: Previous within the first 3 s goes back a track, the skips move 15 s, the volume moves in 1/16
  steps, a command not in the supported list is accepted and ignored, the supported list is notified on subscribe, a
  paused player reports rate 0.0, a reconnect starts with every subscription off. A real phone's player, timing and
  notifications are not modelled.
- **H110 (link throughput, `OURS_AIR_DLE`, `OURS_AIR_LLMAX`, `OURS_AIR_MTU`, `OURS_AIR_CONNINT`).** The data length, PDU
  size, ATT MTU and connection interval are what the switches say, within the Core spec's ranges. Assumed: the
  peripheral's receive buffers hold what it announced in its own LL_LENGTH_REQ. No radio timing is modelled: a larger PDU
  or a shorter interval only changes how many bytes move per connection event of the model.
- **H111 (firmware package sender, `OURS_AIR_OTA`).** The virtual phone follows the message order observed for the vendor's
  phone app: its opening queries, then it answers what the glasses ask for (version, manifest, slices) and reports nothing
  on its own. The start delay, the 20 s query timeout and the 51,200-byte slice limit are the model's. Whether the glasses
  accept and install a package is theirs; the sender does not check the package's content.
- **H112 (app messages from a file, `OURS_AIR_APP_SEND`).** Each message is sent once, at the first connection event at or
  after the one the file names when the central's queue is empty (with SMP, once the encryption is up). A message that
  meets a link still busy with an earlier frame is not sent, and the air log says so. The model does not wait for a reply
  or check one.
- **H113 (sending again, `OURS_AIR_OTA_AGAIN`).** The sender starts over once, from its opening queries, when the answer to
  its installed-OS query after the install names another version than the package. It does so only once per run.
- **H114 (DMA asks a source only for a running channel, on, no switch).** The DMA model checks the global enable, the clock,
  the channel enable and the halt bit before it asks a peripheral source whether a block is ready, because the microphone
  source sets a timer when asked; the source tells the DMA when its answer changes. The other sources answer the same
  either way.
- **H115 (L2CAP reassembly, on, no switch).** A start fragment whose L2CAP length exceeds the PDU waits for continuation
  fragments until the announced length is reached (at most 600 bytes with the header); a continuation that would pass it
  drops the whole PDU, and the air log says so.
- **H116 (a queued PDU waits for a free receive slot, on, no switch).** The central's queued PDU leaves the queue only once
  the guest's receive ring has taken it; while the slot is still full it waits and is sent at a later connection event. On
  an encrypted link the retry uses the same packet counter, so the same ciphertext and MIC, as a link layer
  retransmission would. The queue holds 16 PDUs.
- **H117 (MTU log line, on, no switch).** The air log line for the glasses' MTU response ends with the client MTU and the
  ATT MTU in force, for example `server MTU 23 (client 23, ATT MTU 23)`. Text only; nothing the guest sees changes.
- **H118 (no data during the encryption start, on, no switch).** After the central's LL_ENC_REQ (the STK path, where the
  central starts the encryption) and until the peripheral's LL_START_ENC_RSP or a reject, the central sends only Empty
  PDUs, LL_TERMINATE_IND and the PDUs the procedure needs, as the Core spec (version 7.0, Vol 6 Part B 5.1.3.1.1)
  requires; other queued PDUs wait in order. A peripheral that follows 5.1.3.1.3 would otherwise end the link with error
  0x3D.

`OURS_NAND_TRACE=3` is a diagnostic, not an assumption: it adds the controller's plain configuration registers to the NAND
trace.

## Checking it

`tests/ours/run-scn-test.sh` builds the parser and the trigger engine with address and undefined-behaviour checking and runs: the engine against
synthetic events (no guest), the error messages of the parser, deletion and replacement of every word of the example above, and 30000 byte-level
mutations of it.
