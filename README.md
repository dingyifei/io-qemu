<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# io-qemu

An emulator for the system-on-chip family used in BES2800-class smart glasses, built as a QEMU 8.2.10 tree
(`qemu-system-arm`). It boots a firmware package that **you** supply, from a device that you own, and lets you watch the
display, send knob and crown input, and read the logs the guest writes. It is a tool for studying how that firmware
behaves on a desk, without the device.

QEMU's own readme is `README.rst`; it stays as it is.

## What it looks like

![The launcher carousel of a stock 1.0.6.11 firmware](docs/images/carousel-stock-1.0.6.11.png)

Stock 1.0.6.11, started from its own OTA package without font files: the launcher's first card. The label under the icon is drawn as a box because the font files are supplied by the user.

![The launcher carousel of a TMG12 C4 build](docs/images/carousel-tmg12-c4.png)

A TMG12 C4 build (a patched firmware, started from its own package without font files): the carousel with its nine entries.

![The pairing prompt of a stock 1.0.6.11 firmware](docs/images/pairing-prompt-stock-1.0.6.11.png)

Stock 1.0.6.11: the pairing prompt that appears while no phone is connected (the virtual central answers it; see `docs/central.md`). Chinese text is drawn as boxes because no font files were supplied.

![The local web UI](docs/images/webui.png)

The local web UI (`tools/webui`) in a browser, with a frame of the TMG12 C4 run above. This capture used the mock control socket of `tools/webui/mock_qb.py`, so the virtual time and the reply log on the page are synthetic. The page itself is as the tool draws it.

All four pictures are renders of the stock firmware's own user interface by the emulator, shown by the owner's decision; no licence to any vendor material is granted by them (see `NOTICE` section 4).

## What is in this tree, and what is not

- In: QEMU 8.2.10, a set of device models for the SoC and its peripherals, and our own models, hooks and tools.
- **Not in: any firmware bytes.** There is no firmware, no flash or NAND image, no snapshot and no memory dump in this tree. The only
  pictures are the four screenshots in `docs/images/` (rendered frames of the emulator, listed below the introduction). Whatever the emulator needs from a firmware package is read from your own package at run time, or
  from a configuration file that you fill in.
- **In, and written from reading firmware and device logs: hardware models.** The device models of this tree include
  register-level behaviour of peripherals, the wiring of the board, a model of the exchange memory of the Bluetooth LE
  controller, the pixel formats of the GPU, and the chip models behind the chip reset, second boot image, extra DMA instance
  and NOR remap switches. They were written from reading the firmware and from logs of the device.
  They hold what was learned, not bytes of a firmware. They are listed in `scripts/keep-hits.tsv` under OWNER-PUBLISHED:
  the owner of this tree decided on 2026-11-15 that they are published (chip register behaviour is a hardware fact), and on
  2026-11-26 the same for the chip models. Some listed blocks were edited after they were listed; the table gives their
  current lines.
- **Not in: QEMU's prebuilt firmware blobs and ROM sources.** QEMU 8.2.10 ships binary firmware for other machines
  (`pc-bios/`) and the sources of some of it as git submodules (`roms/`). This emulator needs none of it, and neither is in
  this tree (`roms/` is an empty folder). They are in the QEMU 8.2.10 release (`qemu-8.2.10.tar.xz` from download.qemu.org);
  the omitted paths are listed in `scripts/release-omitted.list`.
- **In, by the owner's explicit decision: the virtual Bluetooth LE central.** It plays the phone's side of the Bluetooth link, so that
  a stock launcher that waits for a phone shows its menu (`docs/central.md`, `hw/arm/ours_btc_air.c`). It implements an application
  protocol and a memory layout that we observed in the stock firmware and in the vendor's own phone app, for interoperability. It
  contains no firmware image and no vendor document, but it does hold protocol constants of the vendor's application protocol (one fixed
  16-byte constant and the service and characteristic UUIDs; `NOTICE` section 4a lists them). The owner waived, for this component only, the rule that firmware-derived content
  stays out; `NOTICE` section 4a says so.
- The emulator does not run without your package. Started with neither `nor-image` nor `-kernel`, it prints
  `miband-best1700 requires a NOR image: -machine nor-image=FILE ... or -kernel FILE` and stops.

## Licence in two sentences

QEMU and our additions are free software under the GPL (see `COPYING` and `NOTICE`). A part of the tree comes from the
separate bes-qemu project, which grants no licence for those files and calls its contributors' rights unconfirmed, so
this repository grants none either: read `NOTICE` and `NOTICE-bes-qemu-files.txt` before you copy or pass on anything.

## Build

You need a C compiler (clang or gcc), `ninja`, `python3`, `meson` (QEMU can use its bundled copy), `pkg-config`, GLib and
pixman development files, and **libfdt** (the device-tree library of dtc). On macOS: `brew install ninja pkg-config glib pixman dtc`.
On Debian or Ubuntu: `apt install ninja-build pkg-config libglib2.0-dev libpixman-1-dev libfdt-dev git ca-certificates gcc
clang python3-venv bzip2` (checked on clean Ubuntu 24.04, arm64; `configure` needs `python3-venv` for its virtual environment
and `bzip2` (meson.build asks for it), and `git` with `ca-certificates` for the subprojects it clones). The build itself needs
only one of `gcc` and `clang`; the tests need `clang`: the GPU detector qtest builds its short guest programs with it, and the
host tests under `tests/ours/` (`run-fwprofile-test.sh`, `run-scn-test.sh`, `run-air-test.sh`) use it unless you set `CC=gcc`.
`configure` builds a Python virtual environment with your `python3`. Pip 25.2 and later no longer ship a module that QEMU
8.2's `python/scripts/mkvenv.py` needed (older trees stop with `found no usable distlib, please install it`); this tree
carries upstream QEMU's fix (commit 6ad034e7, "mkvenv: Support pip 25.2"), checked with pip 26. If `configure` still stops
in that step, give it another Python: `configure --python=/path/to/python3 ...`.

**The archive does not configure offline.** The archive holds only the `.wrap` files of QEMU's subprojects (`subprojects/*.wrap`),
not the subprojects. `configure` needs `keycodemapdb` and, unless a system libfdt is installed, `dtc`; when the folders are not
in `subprojects/` it clones them from gitlab.com (it needs `git` and a network connection). Installing libfdt removes the need
for `dtc` only. What was checked, with this archive, on one macOS host that has no libfdt:

- `configure --disable-download` with no subproject folders stops with `ERROR: missing subprojects ... Do not use 'git archive' or
  GitHub download links` (so the archive does not configure offline);
- with checkouts of `keycodemapdb` and `dtc` put into `subprojects/` by hand (the commits named in their `.wrap` files) and no
  `--disable-download`, `configure` succeeds without any network access and `ninja -n qemu-system-arm` plans the build;
- with those folders but with `--disable-download` and no system libfdt, `configure` stops with `C shared or static library 'fdt'
  not found` (QEMU asks for a system libfdt when downloads are off).

Not checked: a build with libfdt installed and `keycodemapdb` cloned over the network. For an offline build use the second form
or install libfdt and place `keycodemapdb` by hand.

Build out of tree. Map the source directory and the build directory to fixed names in the compiler's file names, debug
information and `__FILE__`, so that your home directory does not end up in the binary. Start in the extracted source directory
(the folder that holds this file); the block leaves your shell in the build directory:

```sh
SRC=$(pwd)
mkdir -p ../build-io-qemu && cd ../build-io-qemu
BLD=$(pwd)
PM="-ffile-prefix-map=$SRC=/src -ffile-prefix-map=$BLD=/build -fdebug-prefix-map=$SRC=/src -fdebug-prefix-map=$BLD=/build -fmacro-prefix-map=$SRC=/src -fmacro-prefix-map=$BLD=/build"
"$SRC/configure" --target-list=arm-softmmu --disable-docs --disable-tools --disable-user \
    --disable-guest-agent --disable-slirp --disable-sdl --disable-gtk --disable-curses --disable-opengl \
    --disable-gnutls --disable-capstone --disable-kvm --disable-werror \
    --extra-cflags="$PM" --extra-objcflags="$PM"
ninja qemu-system-arm
```

The options are the ones QEMU's `configure` documents (`configure --help`); the `--disable-*` list only removes
features this emulator does not use, so you can drop any of them. The omitted firmware blobs (above) do not stop the
build: `meson.build` and `pc-bios/meson.build` use only the blobs that are present.

**Compiler and host.** The tables that describe the layout of the machine state (`hw/arm/s4_tables.inc` and
`hw/arm/s4_asserts_*.inc`, which assert exact struct sizes and offsets at compile time) were generated with clang on one host
(macOS, arm64). **Only that build was verified**: clang on macOS arm64. A build with another compiler, another ABI or other
configure options can fail on one of those asserts. If it does, regenerate the tables from your own build tree: configure with
clang so that `compile_commands.json` exists, then run `B=<your build directory> scripts/s4-tables/gen_all.sh` from the source
directory and build again. That was not tried on any other host.

### Finish the binary before you share it

Still in the build directory of the block above (`SRC` is still set; otherwise `SRC` is the extracted source directory):

```sh
"$SRC/scripts/finish-binary.sh" qemu-system-arm
"$SRC/scripts/check-release.sh" "$SRC" --binary qemu-system-arm --allow-skip --git-tracked
```

`--allow-skip` is needed because the scans for firmware-derived text need files that only the owner of a firmware has (the
check prints `INCOMPLETE`; the exit status stays 0 only if every check that could run passed, and without `--allow-skip` an
incomplete run exits with status 2). Check (h) is the one that matters for the binary. With `--git-tracked`, when `SRC` is
a git clone, the check reads only the files git tracks: the clone's `.git`, the build output and the subprojects that
`configure` clones are left out. It runs git with `core.fsmonitor` and hooks turned off; if git cannot list the clone (for
example it belongs to another user, see `safe.directory`) or `SRC` holds no `.git`, the check says so and reads every file.
Every `--git-tracked` run ends with a line saying that it was a checkout check, not a release check, also when git did not
list the tree (the line then says that every file was read, but the relaxed user-name rule was used). Without `--git-tracked` a directory is
read whole, as an archive always is, `.git` included, and the run is a release check: it counts your user name anywhere (see
"Export and checks"). A release is the archive of `scripts/export-release.sh` (below); check that archive.

**On macOS this step is required before you give the binary to anybody.** The compiler options above do not reach the
paths that the macOS linker writes into the debug map of the symbol table, so a binary that was only built still holds the
absolute path of your build directory, and with it your home directory and user name, thousands of times.
`scripts/finish-binary.sh` removes the debug map (`strip -S`), signs the file again with an ad-hoc signature
(`codesign -s - --force`; a changed arm64 binary does not run without one) and then searches the whole file for your home
directory and user name. In the binary the user name is searched as a path component (right after `/` or `\`, and not
followed by a letter or digit, so `/tmp/name-build` counts), where a build
leaves it, so a name that is also an ordinary word, such as `root` or `builder`, does not match the binary's own text;
`--user-substring` searches it anywhere, case-insensitive. The path-component rule misses the name after any other
character (`-`, `_`, `~` or a letter): if your user name is not an ordinary word, run `finish-binary.sh --user-substring`
instead. It changes the file in place, so keep a copy if you want the
unfinished one. Check (h) of
`scripts/check-release.sh --binary` accepts only a finished binary: it fails on any home path or user name, on remaining
debug-map entries and on a signature that does not verify. It searches the user name by the rule of its run: as a path
component in the checkout check above (`--git-tracked`, the rule of `finish-binary.sh`), anywhere in a release check. A
ninja rebuild replaces the finished file, so run the step again after every build. A boot snapshot (below) is tied to the
build that made it: take snapshots with the binary you keep.

`qemu-system-arm -machine help` lists the machines. The one this tree is for is `miband-best1700`;
`qemu-system-arm -machine miband-best1700,help` lists its properties. (`miband-best1502p` is a second, smaller machine
of the tree; nothing here is documented for it.)

## Prepare run images from your OTA package

The emulator needs run images built from your firmware package. They are built by the image tool in `tools/image` (Python 3,
standard library only; its readme is `tools/image/README.md`):

```sh
python3 -I tools/image/build_image.py build   --package PKG --out NEWDIR [--config CFG.json] [--font-dir DIR] [--factory-blob FILE]
python3 -I tools/image/build_image.py verify  --package PKG --out NEWDIR
python3 -I tools/image/build_image.py inspect --package PKG [--config CFG.json]
```

`PKG` is the folder or ZIP the update service gave you; it is only read. `NEWDIR` must not exist and must be outside the
package and outside this tree: images are your data, and the release checks refuse a tree that contains them. The builder
checks every file of the package against its manifest (size and MD5), finds the partition tables by their structure and
places the files; where it cannot decide it refuses and tells you what to put in the config file. The config file is
yours (`tools/image/README.md` lists its keys); no address, partition name or firmware name is built into the tool.
`--nand-image` and `--nand-package` take an existing NAND image or the NAND file set of a second package of the same release.

What it writes into `NEWDIR`:

| File | Use |
|---|---|
| `nor-full.bin` | the whole application flash chip; loaded with the machine property `nor-image=nor-full.bin` (no `-kernel` needed) |
| the two files named in the config's `cores` (for example `bth.bin` and `cp.bin`) | the images of the other two cores, for the properties `bth-image` and `cp-image` |
| `nand/nand-data.img` | the NAND image; passed to the emulator as `OURS_NAND_IMAGE` |
| `machine-properties.txt` | one line of `key=value,...` machine properties the builder could derive from the package; append it to `-machine miband-best1700,` |
| `fw-profile.json` | the firmware profile (below): the keys the builder could derive |
| `fw-profile.template.json` | the keys only you can supply, each reading `FILL-IN` |
| `image-profile.json`, `build-report.json` | what was derived and how, for reading |

**The OTA package contains no fonts.** A NAND image built from the package alone has no font data: the guest cannot mount
its font partition, formats it itself, and some screens then show missing-glyph boxes where text should be. For a correct
picture you must supply your own font files: `--font-dir DIR` puts the files in `DIR` at the root of the NAND partition that
`nand.font_partition` names in your config, and the build report labels them as your input. The emulator cannot supply them
and this tree does not contain any.

### The firmware profile

Values that belong to one firmware release are not in the source. The emulator reads them from the JSON file named by the
environment variable `OURS_FW_PROFILE` (format, limits and every key: `docs/fwprofile.md`). Without the variable, every
feature that needs such a value stays off. The builder fills the keys it can derive from the package structure. These
keys it cannot know are **yours to supply**, from the template:

| Key | What it is for |
|---|---|
| `nor.tail_size` | size of the erased, read-only flash window the machine maps directly after the 16 MiB flash window, for guest code that copies past the end of the flash; without it nothing is mapped |
| `bth.gpio_status_base` | three addresses, needed when you switch on `OURS_IMU_SAMPLES` and the second core boots from its own image |
| `bth.gpio_gate0` | one address, same condition |
| `btc.regstub` | base and size pairs: read-back register files in the controller core's address space (the variable `OURS_REGSTUB_BTC` replaces it) |
| `btc.selfclear` | address and bit pairs: command bits that read back clear after the guest writes them (the variable `OURS_SELFCLEAR` replaces it) |
| `dma2.base`, `dma2.irq` | address and interrupt line of a third DMA instance, needed only when you switch on `OURS_DMA2` (below) |
| `chip_reset.inject_clear` | a 32-bit mask of boot-mode bits that an injected reset clears after it ORs its own bits in (`OURS_CHIP_RESET_INJECT`, below); without it nothing is cleared |
| `boot_remap.start`, `boot_remap.end`, `boot_remap.target` | the NOR remap window that `OURS_BOOT_REMAP` (below) turns on after every reset; needed only with that switch |
| `boot_remap.if_offset`, `boot_remap.if_value` | optional condition of that preset: a NOR offset and the 32-bit word it must hold |

You learn the values by running your firmware and reading its logs; none of them is in this repository. The profile bytes
are part of the boot-snapshot key.

## Run, watch, send input

The machine is started with the builder's `machine-properties.txt` plus the model choices below. `OUT` is the builder's
output folder: run the commands with `OUT` as the working directory (`cd OUT`), because the image names in
`machine-properties.txt` are relative to it. This is the start line that was used to check that this release starts on a stock package (without the virtual
central, frames written to `frames/`; the central is added in the next section). The `OURS_*` variables other than the profile and the NAND image switch peripheral
models and logs on and take no firmware values:

```sh
mkdir frames
MP=$(sed 's/,tee-image=[^,]*//' machine-properties.txt | tr -d '\n')   # nor-image carries the entry shim
OURS_FW_PROFILE=fw-profile.json OURS_NAND_IMAGE=nand/nand-data.img \
OURS_LCDC=1 OURS_LCDC_OUT=frames OURS_LCDC_MAX_FRAMES=10000 \
OURS_PMU_RTC_BES=1 OURS_BTC_IPC_HOST=2 OURS_LENIENT=modem,baseband,aon,power,bthpower,gpio,cpudump,dma \
OURS_MAG=1 OURS_LIGHT=1 OURS_LED=1 OURS_IMU=1 OURS_BATT=1 OURS_KNOB=1 OURS_GPU_WITHHOLD_UNRENDERED=1 \
qemu-system-arm -machine "miband-best1700,$MP,bth-real-boot=on,btc-real-boot=on,bth-nor-die-count=1,cp-real-boot=on,btc-cpudump-sample-ns=1000000" \
    -smp 4 -icount shift=3,align=off,sleep=off -display none -serial file:serial.txt -monitor none -nic none -no-reboot \
    -device miband-gpio-button,target=/machine/gpio,pin=1,active-low=true,key-code=f12
```

The machine requires `-smp 4` when `btc-real-boot=on` (three cores without it). `-icount` makes timing repeatable. The
frame folder `OURS_LCDC_OUT` must exist and be writable (the start stops with an error otherwise; a later write failure is reported once), and the frame log stops at 500 frames unless
`OURS_LCDC_MAX_FRAMES` raises the cap. The `pin=1` of the crown button device is the board wiring used in the project's own
start lines; it is not derived from your package and may differ for yours.

### Stock launchers need a connected phone: the virtual central

The stock launcher of the stock packages this release was checked with stays on its pairing screen until a phone is bonded and
connected over Bluetooth. Started as above, such a firmware boots and draws the pairing prompt, and nothing you press opens the menu.
The virtual central (`docs/central.md`) plays the phone: add its variables and a scenario that presses the knob and the crown
(examples with times of our own runs; `docs/scenarios.md`). The block below is for a package alone, so without fonts: it uses
`docs/stock-menu-nofont.scn`; if your images carry fonts (`--font-dir`), copy `docs/stock-menu.scn` instead:

```sh
cp "$SRC/docs/stock-menu-nofont.scn" stock-menu.scn
mkdir frames
MP=$(sed 's/,tee-image=[^,]*//' machine-properties.txt | tr -d '\n')
OURS_SCENARIO=stock-menu.scn OURS_INPUT_LOG=press.log \
OURS_AIR=1 OURS_AIR_CENTRAL=15 OURS_AIR_GATT=1 OURS_AIR_SMP=1 OURS_AIR_SMP_DIST=1 OURS_AIR_LATEBOND=1 \
OURS_AIR_APP=1 OURS_AIR_APP_CREATEBOND=1 OURS_AIR_APP_BONDQ=1 OURS_AIR_APP_SYNCTIME=1 OURS_AIR_LOG=air.tsv \
OURS_FW_PROFILE=fw-profile.json OURS_NAND_IMAGE=nand/nand-data.img \
OURS_LCDC=1 OURS_LCDC_OUT=frames OURS_LCDC_MAX_FRAMES=10000 \
OURS_PMU_RTC_BES=1 OURS_BTC_IPC_HOST=2 OURS_LENIENT=modem,baseband,aon,power,bthpower,gpio,cpudump,dma \
OURS_MAG=1 OURS_LIGHT=1 OURS_LED=1 OURS_IMU=1 OURS_BATT=1 OURS_KNOB=1 OURS_GPU_WITHHOLD_UNRENDERED=1 \
qemu-system-arm -machine "miband-best1700,$MP,bth-real-boot=on,btc-real-boot=on,bth-nor-die-count=1,cp-real-boot=on,btc-cpudump-sample-ns=1000000" \
    -smp 4 -icount shift=3,align=off,sleep=off -display none -serial file:serial.txt -monitor none -nic none -no-reboot \
    -device miband-gpio-button,target=/machine/gpio,pin=1,active-low=true,key-code=f12
```

`fw-profile.json` here is your filled profile (above); `SRC` is this tree. `docs/stock-menu.scn` presses the knob at 33 s and the crown at 35.2 s of virtual time; `docs/stock-menu-nofont.scn` adds a second crown
press at 46.2 s (the times are an example, see `docs/scenarios.md`).
Which file: with fonts in the images the single press of `docs/stock-menu.scn` is enough, and all three stock releases we checked (1.0.6.11,
TMG12 C4, 1.0.5.12) reach their menu. Without fonts the first press only wakes the pairing view; the central connects about 1 s after it and the
launcher shows a short "connected" animation and then its home screen with the cards; the second press of the no-font file, at 46.2 s, opens the
carousel menu on 1.0.6.11 (about 47 s) and on TMG12 C4 (about 47.2 s). Stock 1.0.5.12 reaches its menu with either file (its home screen
comes at about 42.6 s without fonts and 29.5 s with). Without fonts the text is drawn as boxes. A firmware that does not wait for a phone does
not need the central.

The central has more switches than this start line uses: link throughput (data length, PDU size, ATT MTU, connection
interval), ordinary app messages from a file, a firmware package sender and a phone-side AMS and ANCS server. Each is off
unless set; with all of them unset the knobs change nothing. The central's fixes H115 to H118 are always on.
`docs/central.md` lists the switches, says when each is read and what it assumes.

### Display

The emulator models the display controller and the GPU the guest draws with. With `OURS_LCDC=1` and `OURS_LCDC_OUT=folder` it
writes the frames as PNG files and an index. The host-side helpers in `tools/` read that folder: `tools/render` turns it into a
video, and `tools/webui` is a local page (127.0.0.1 only) that shows frames and sends commands to the input socket. Each has
its own readme. They run on your machine and only read what the emulator writes.

### Input

- **Input socket.** `OURS_INPUT_SOCK=<path>` opens a local UNIX-domain socket that applies knob and crown commands inside the
  emulator (protocol: the top of `hw/arm/ours_input_sock.c`). `OURS_INPUT_LOG=<file>` writes a press log, and
  `OURS_INPUT_REPLAY=<log>` replays one. All three are off unless set.
- **Scenario file.** `OURS_SCENARIO=<file>` (manual: `docs/scenarios.md`) does the same from events of the machine instead of a
  clock: "when the display has started its 5th frame, turn the knob one click". Triggers are frames, virtual time, GPIO
  levels and edges, and CPU accesses to a window you name. The addresses, pins and times in a scenario are yours; none are
  built in. Knob actions need `OURS_KNOB=1` and crown actions need the button device above. A scenario run is a full boot: it
  cannot be combined with `OURS_INPUT_REPLAY` or `OURS_S4`.
- **Logs.** The guest's serial output and the emulator's own trace output are plain text. `OURS_AP_SAVE` writes a range of
  guest memory to a file at a virtual time (the guest's own log ring can be read from memory this way); the addresses are
  yours, and a file name must be a plain name. A malformed entry (a name with `/` or of 96 characters or more, a field that is not a number, a length outside 1 to 0x400000) stops the start with an error.

### Diagnostics

Read-only, off unless set; every address, offset and size is yours.

- **PC sampler.** `OURS_PC_SAMPLE=<core or -1 for all>:<start ms>:<end ms>:<period ms>` prints one `pcsamp:` line per core and
  period of virtual time with pc, lr, sp and the halted flag (the pc as of the last translation block, so approximate). It is
  installed when the second core boots its own image (`bth-real-boot=on`). `OURS_PC_SAMPLE_CUR=<hex address>[:<hex
  offset>[:<size>]]` adds the 32-bit word at that address as `cur=` (for example a pointer your guest keeps to its running
  task), with an offset also the 1, 2 or 4 bytes (4 when no size is given) at that pointer plus the offset as `field=` (`none`
  when the word is 0, when pointer plus offset is not RAM or ROM, so that no device register is ever read, or when the read
  fails), then the exception number and basepri. A malformed value stops the start with an error, also when the sampler is
  not installed.
- **GPU fade capture.** For checking how the GPU model blends a faded draw (paint mode 0xa101 with a pen alpha below 0xff).
  Each of the two variables is on when set to any non-empty value. `OURS_GPU_FADE_DIR=<folder>` writes each submission whose
  only draw is such a draw to `<folder>/cap-NNN/` (at most 24): `target-before.bin` and `target-after.bin` (the draw's own
  target as the GPU states give it at the draw: address, row stride and height), `source.bin`, `states-le.bin` (all 4096 GPU
  states at the draw) and `meta.txt`. A target of more than 4 MiB (row stride times height), of 0 bytes or not all in RAM is
  not captured; a source of 1 MiB or more, or not readable, is left out (no `source.bin`, `source_bytes=0` in `meta.txt`). No
  address is built in. `OURS_GPU_FADE_LOG=1` (any non-empty value) writes one `ours-fadelog` line (time, source format, pen)
  for each of the first 600 draws in that mode to the QEMU log (`-d unimp`). With `MIBAND_GPU_VERIFY=1`, which draws every
  draw twice, each draw is still noted once. The bytes after are the model's output, not the chip's.

- **NAND write log.** `OURS_NAND_WLOG=<file>` (off when unset or empty) writes one tab-separated line for each program and
  each block erase that the NAND model stores: virtual ms, `program` or `erase`, and the row (for an erase, the block's
  first row). The file is created when the NAND device starts and gets a `start` line first, so a log that holds only that
  line means nothing was stored. A file that cannot be created is not reported: check that it exists.

`tests/ours/test_best1700_diag_qtest.py` checks the PC sampler and the GPU fade capture with synthetic values (run it like
the chip-reset qtest below).

### Boot snapshots

`OURS_S4=1` and the other `OURS_S4_*` variables (documented at the top of `hw/arm/s4_snapshot.c`) save and load a snapshot of
a booted machine. A snapshot loads only into the same build with the same inputs: its key holds the emulator build, the
images, the profile bytes, the `nor-image` bytes and the relevant environment, and a mismatch is refused. Snapshots are not
portable across builds. The table that describes the layout of the machine state changed in r12 (the table hash
is `8bf1085554da204c`; an earlier build had another), so a snapshot made by any earlier build of this emulator does not
load here. Make your snapshots with the binary you keep.

Every `OURS_*` and `MIBAND_*` variable other than the snapshot's own and the input socket's is part of the key: most by
their value, a few named in `hw/arm/s4_guard.h` by the content of the file they name or only by being set. The newer
switches that name a file (`OURS_MIC_FILE`, `OURS_NAND_WLOG`, `OURS_AIR_APP_SEND`, `OURS_AIR_OTA` and the other
`OURS_AIR_OTA_*` paths) are keyed by the name, not by the file's content. `OURS_CODEC=1` refuses to save a snapshot once
the guest has touched the microphone's chip (below). The state of the firmware package sender, of the app message list, of
the NAND write log and of the advertising-command hold is not saved in a snapshot, and nothing refuses for them: do not
rely on them across a load. The AMS and ANCS server's state is saved only when `OURS_AIR_AMS` is on, so `OURS_AIR_AMS` unset
adds nothing to a snapshot.

### Chip reset, second boot image, extra DMA instance, NOR remap

These switches model what a guest does around a reset of the chip and when one boot image hands over to another. The
switches that take `1` are off when unset or empty and on when set to exactly `1`; any other value stops the start with an
error. `OURS_NAND_TRACE` takes a level, read as a number (unset or 0 is off). With `OURS_CHIP_RESET`, `OURS_DMA2` or
`OURS_FLASH_REMAP` set (the other two switches need one of them) a boot snapshot (`OURS_S4`) is refused, because their state
is not in the snapshot tables. They are harness assumptions, numbered H86 to H91 and described in `docs/scenarios.md`: what
this emulator does, inferred from how a guest uses the hardware or chosen by you, and not read from the silicon. With all of
them unset the machine behaves as before.

- **`OURS_CHIP_RESET=1`** (H86, H87). When the guest on the application core sets the chip-reset bit of its always-on clock
  unit, the emulator performs one system reset that keeps the boot-mode word of the always-on unit, RAM, NOR (also inside a
  `-kernel` image, which QEMU's loader would otherwise write again), NAND and the virtual clock; everything else is reset as at
  start. The same switch lets a first boot image hand over to a second one: a status bit of the system-control mode register
  follows the mode bit the first image leaves set, and the key values a guest writes to the PMU's identity register before a
  reset are not stored, so that register keeps reading the chip identity. Run without `-no-reboot`, or the first reset ends the
  run (the start banner warns). Each request prints one `ours-reset:` line, and each completed reset two (`done`, and
  `AP NOR kept` with the number of NOR bytes it put back).
- **`OURS_CHIP_RESET_INJECT=<ms>:<hex bits>[,...]`** (H90, needs `OURS_CHIP_RESET=1`). Resets of that kind at virtual times
  you choose, without the guest asking: a comma list of at most 16 entries in ascending order of time (ms at most 86400000).
  `<ms>:<hex bits>` ORs the bits into the boot-mode word of the application core's always-on unit, then clears the bits of
  the profile key `chip_reset.inject_clear` if your profile has it, and takes the reset; `<ms>:0` is a reset that changes
  nothing first (no bit is ORed in or cleared). With `OURS_CHIP_RESET=1`, a `chip_reset.inject_clear` that is not a 32-bit
  number (the template's `FILL-IN` included) stops the start with an error that names it. `<ms>:z` takes the reset and sets
  the boot-mode word of every core to 0 after it. RAM, NOR and NAND are kept in both forms, so `z` is a reset with the
  boot-mode word cleared and nothing more, not a power loss. An entry that comes due while a reset is still pending is dropped
  (its bits stay ORed in). Each entry prints one `ours-reset: injected entry` line when it comes due; a dropped entry prints a
  second one that ends in `dropped: a reset is already pending`. The scenario action `chip-reset` (`docs/scenarios.md`) does
  the same from a scenario step.
- **`OURS_DMA2=1`** (H88). A third DMA instance on the application core, with the register layout of the first two and the
  NAND controller's DMA port wired as on the first. Its base address and interrupt line are the profile keys `dma2.base` and
  `dma2.irq`; without them the start stops with an error that names the key.
- **`OURS_FLASH_REMAP=1`** (H89). The four remap windows of the application core's NOR controller: an enabled window makes
  reads and instruction fetches of one flash range, through the cached and the non-cached flash view, return the bytes of
  another range. Programming and erase are not redirected. Each change prints one `ours-remap:` line.
- **`OURS_BOOT_REMAP=1`** (H91, needs `OURS_FLASH_REMAP=1`). A remap preset, for a guest that expects a boot ROM or loader to
  have turned a remap window on before it runs. After every reset (the first boot included) window 0 is programmed from the
  profile keys `boot_remap.start`, `boot_remap.end` and `boot_remap.target` and enabled, as a guest register write would do
  it; with `boot_remap.if_offset` and `boot_remap.if_value` only when the 32-bit NOR word at that offset holds that value.
  A missing start, end or target key, and any of these keys that is present but malformed (not a number, the template's
  `FILL-IN` included), stops the start with an error that names it. Each reset prints one `ours-boot-remap:` line.
- **`OURS_NAND_TRACE=3`.** The NAND controller trace (level 1: commands and registers, level 2: also the data aperture) also
  logs every access to the controller's plain configuration registers.

`tests/ours/test_best1700_chip_reset_qtest.py` checks the chip reset, the reset injection and the remap windows with synthetic
images and made-up profile values only (no firmware): run it with
`MIBAND_BEST1700_QEMU=<path to qemu-system-arm> python3 tests/ours/test_best1700_chip_reset_qtest.py -v` from the top of the
tree.

### GPU detectors

Two opt-in checks for drawing faults that the emulator would otherwise hide, because here the GPU reads guest RAM directly
and there is no data cache. Both are harness assumptions (H92, H93; `docs/scenarios.md`). They are off when unset or empty;
with both unset nothing is installed and the machine behaves as before. Flags are printed as guest errors
(`gpu-detect guest error: <kind> ...`, shown with `-d guest_errors`), and a `gpu-detect summary:` block with flag counts
and coverage counters goes to stderr at exit. The windows are yours to choose: this tree suggests none (the qtest uses synthetic test windows only).
Either switch needs single-threaded TCG (`-icount ...` or `-accel tcg,thread=single`) and cannot be combined with
`MIBAND_GPU_VERIFY=1`; both start refusals exit with status 1. The two windows must not overlap: overlapping addresses
are refused at start, and two aliases of the same RAM are refused (exit 1) when the second window is first used.

- **`OURS_GPUDET_JUNK=<addr>:<len>`** (H92). After each GPU submission the window is filled with a noise byte derived from
  each address (never 0x00 or 0xff). A run of `OURS_GPUDET_JUNK_RUN` (default 8, 1 to 1024) consecutive texel reads in
  the window that still equal the noise gives one `junk` flag: the GPU read bytes that the guest did not write since the
  last submission. An immediate re-read of the same byte is not counted again, so point, linear and scaled sampling all
  build runs. This writes guest memory, so a run with it on is not a control; use it on a buffer the guest rewrites before
  each GPU use. The window must be writable RAM; a ROM or flash window never resolves, so nothing is checked there.
- **`OURS_GPUDET_STALE=<addr>:<len>`** (H93, `<addr>` 32-byte aligned). Treats the window as write-back cacheable and keeps
  a shadow of what memory would hold: a line clean (DCCMVAC, DCCMVAU, DCCIMVAC) by the chosen core (`OURS_GPUDET_CORE`, default 0)
  copies the line into the shadow, a set/way clean copies the whole window, and GPU writes update it. Flags: `stale` (the
  GPU samples a byte that differs from the shadow: written and not cleaned), `stale-target` (a blended destination byte
  differs), `inval-drop` (an invalidate discards a CPU or DMA write not yet in memory). After a flag the line is resynced
  and repeats are counted per line. Not guest-visible. Give the alias that you want treated as cacheable; the GPU's reads
  through any alias of that RAM are checked.

Each window is resolved to host memory once, on first use; a later change of the memory map or of a security gate for
that range is not seen by the detectors.

`tests/ours/test_gpu_detect_qtest.py` checks every flag kind with a positive and a negative case and the start refusals,
with synthetic values only (run it like the chip-reset qtest above; it needs `clang` for its short guest programs).

### GPU source origin

The GPU model reads the image unit's state 0xa2d as the origin, in texels, of the source rectangle inside the source
image: x in bits 0 to 15, y in bits 16 to 31. The rectangle's size is state 0xa2f, the image base 0xa29 and its stride
0xa2b, so texel (u, v) of the rectangle is texel (x + u, y + v) of the image. The open VGLite driver sends the source
rectangle origin in this state (its rectangle blit and image copy send it; its plain blits and pattern draws send 0).
The origin applies to rectangle blits and to path draws with an image pattern, for every source format and filter.
Earlier versions of this tree ignored 0xa2d, so a draw with a nonzero origin read the start of the image instead.

- On by default, on every machine of this tree that has this GPU model (`miband-best1700`, `miband-best1502p` and
  `bes1503`).
  `OURS_GPU_SRC_ORIGIN=0` restores the old model (0xa2d ignored). Unset, empty or `1` keeps the default;
  any other value is refused at start (exit 1).
- Inferred, not documented: the origin is added in texel space (an odd x origin of a 4-bit format keeps its nibble), and
  the edge of the source (border colour, PAD clamp, filter taps) is the rectangle's edge, not the image's.
- A draw whose origin moves the read past the stride or past the end of RAM is rejected: nothing is drawn.

`tests/ours/test_gpu_srcorigin_qtest.py` checks every accepted source format, as a blit and as a path pattern, with
synthetic values only (run it like the chip-reset qtest above). With `MIBAND_BEST1700_QEMU_REF` set to a binary without
the source origin, it also checks that this binary with `OURS_GPU_SRC_ORIGIN=0` draws the same pixels.

### GPU pictures of a newer release

A newer stock release draws some pictures with source formats and paint modes that earlier versions of this tree left
unrendered. The GPU model now paints them. Each rule is a harness assumption (H96 to H99, `docs/scenarios.md`); none was
compared with the hardware.

- **H96.** A BGRA8888 path pattern sampled LINEAR with PAD (source format 0x01011107) whose sampled row has translucent
  texels is painted when every texel of the row is black. A row that mixes translucent texels with coloured ones stays
  unrendered.
- **H97.** Paint mode 0xe101 (image mode RECOLOR with SRC_OVER) on an A8 source (0x01000102) is painted in the pen colour,
  scaled by the texel's alpha and the pen alpha. Mode 0xe101 on any other source stays unrendered.
- **H98.** The LINEAR filter on two pictures, INDEX4 (0x01010700) and BGRA8888 (0x01010107), with paint mode 0xa101: two
  taps along x in the row that holds v.
- **H99.** The alpha rule of those pictures: 0x01010700 is straight alpha like 0x01000700; 0x01000107 and 0x01010107 are
  taken to hold colour already scaled by alpha, so the pen alpha scales colour and alpha once. At pen alpha 0xff a texel is
  painted as stored. This changes one draw that was painted before: 0x01000107 with paint mode 0xa101 at a pen alpha below
  0xff now has its colour scaled by the pen alpha too.

These rules are always on, with no switch; a draw that none of them covers is handled as before. The first draw that
relies on each rule writes one line to the QEMU log under `-d guest_errors`:
`gpu-assumed: H<n> a25=<source format> a00=<paint mode> a10=<target format>: <what>` (none for 0x01000107).

Host tests, no emulator:

- `tests/ours/run-gpu-formats-test.sh <build folder> [--teeth]` checks the four rules against expected pixels computed
  by `tests/ours/gpu_formats_expect.py`. The build folder is only read, for the compile flags of `miband_gpu.c`. `--teeth`
  also builds broken copies of the model, one change each, and fails if the test misses one. `GPU_TEST_LOG=1` prints the
  model's log lines.
- `tests/ours/run-gpu-replay.sh <build folder> <older miband_gpu.c> FOLDER...` runs command buffers you recorded through
  an older copy of the GPU model and through this one, and compares what they write; exit 0 means nothing the older model
  painted changed. A folder holds either `stream-*.bin` files (recorded with `OURS_GPU_STREAM_DIR=<folder>`) or the draw
  dump's `draw-NNN` folders (`MIBAND_AGGRESSIVE_DUMP_DIR`). `GPU_REPLAY_EXPECT=<a25>/<a00>[,...]` (8 hex digits each)
  names draws whose pixels are meant to change: they are counted and listed, not failed. `GPU_REPLAY_PER_PIXEL` (any
  value) also runs the per-pixel path, and `GPU_REPLAY_OUT=<folder>` writes the new model's target of each dumped draw.
  Both models start from the same made-up memory, so the replay shows that two models agree, not that a picture is
  right. No recording ships with this tree.

### Microphone chip, held GPIO pin, Bluetooth controller fixes

These are model changes of the chip and the board. The microphone and the held pin are off unless set; the two
controller fixes are on by default.

- **`OURS_CODEC=1`** (H100 to H103, needs `bth-real-boot=on`; without it the switch is ignored). Maps a register model of the audio chip at 0x50300000 into all three cores, as far as
  the microphone of capture block 2 needs it: its samples appear at the chip's data port at the rate and channel count the
  guest set up, paced by the virtual clock, and the Bluetooth core's second DMA takes them. No sound output, filters, gain,
  clocks or chip interrupts. Unset or any other value leaves 0x50300000 to the Bluetooth core's peripheral window as in
  earlier versions. The first access prints one `ours-codec: first access` line; each switch-on and switch-off of the
  microphone prints one `ours-codec: microphone on` or `off` line (the on line gives the rate). A run in which the guest
  touched the chip cannot save a boot snapshot: its state is not in the snapshot tables.
- **`OURS_MIC_FILE=<file>`** (H103, needs `OURS_CODEC=1` and `bth-real-boot=on`; set without `OURS_CODEC=1`, the start
  stops with exit 1; without `bth-real-boot=on` it is ignored). Raw 16-bit
  little-endian mono samples at the capture rate. Every channel gets the same sample. Each switch-on of the microphone
  starts the file again, and after its end comes silence. Without it every sample is 0. A file that is missing, empty,
  over 256 MiB or of an odd length stops the start with exit 1.
- **`OURS_GPIO_HOLD=<pin>:<0|1>`** (H106). Drives one input pin of the application core's GPIO controller at that level for
  the whole run, resets included. `ours-gpio:` lines say what the guest read from that pin: one at most every 2 virtual
  seconds, and one at once when the level it reads changes. A malformed value or a pin out of range stops the start with
  exit 1. Not refused by a snapshot.
- **Receive slot after a reset** (H107, no switch). A system reset now sets the virtual radio's receive slot back to the
  first descriptor, as the restarted controller sets its receive ring up from the start. Earlier versions kept the old slot
  number across the reset.
- **The controller's restore pulse keeps its timers** (H108). The Bluetooth controller's restore pulse (+0xd00) leaves
  programmed timestamp targets armed; they are armed again once the clock correction ends. Earlier versions erased them.
  `OURS_BTC_RESTORE_DROPS_TIMERS` set to any value other than empty or `0` brings the old behaviour back. The first pulse
  prints one `ours-restore:` line that says which behaviour is in force; later `ours-restore:` lines are rate-limited (every
  pulse for the first 100, then only for the next radio event further away than the correction, at most 2000 such lines,
  and a total every 5000 pulses). With the targets kept, the `-d unimp` line about a past target that is not armed comes
  once per target value, then as a total every 5000.
- **`OURS_BTC_ADV_CMD_DELAY_MS=<0..60000>`** (H108, a test switch, off when unset, empty or 0). Holds the first HCI LE Set
  Extended Advertising Enable command (opcode 0x2039) with enable set of every machine start in the mailbox from the CP
  core to the controller for that many virtual ms, and every command behind it. It needs
  `MIBAND_HCI_MAILBOX_TRACE`; without it, or with another value, the start stops with exit 1. Its hold is not saved in a
  snapshot.

Also on by default, with no switch: the Bluetooth core's second DMA has six channels instead of four (H104), and the DMA
model asks a peripheral source for data only while its channel runs (H114).

Host tests, no emulator: `tests/ours-codec/run-codec-test.sh` (the chip model with the real DMA model, then broken copies
that must fail) and `tests/ours-restore/run-restore-test.sh` (the restore pulse, both behaviours). Both need `clang`, or
the compiler in `CC`.

## Limits

- **It is slow.** Expect about two host seconds per virtual second on a recent laptop (measured on one machine; yours will
  differ). A full boot is a matter of minutes, not seconds.
- **It is not the device.** Timing follows the host and the instruction counter, not the silicon: the same firmware can
  take different paths from the device. Radio, power, sensors, audio and the display pipeline are modelled only as far as
  the firmware needs to run. A result in the emulator says what the model did, not what the hardware does.
- **Host-timing effects remain.** `-icount` makes runs repeatable on one host and one binary; it does not make them equal
  to a run on another host or another build. Wall-clock timers and the input socket's arrival times are not part of the
  guest's virtual time.
- **Images built from the package alone differ from hand-made ones.** Compared with images put together by hand for an
  earlier internal version, the builder's images shift guest timing by a few milliseconds and, with the builder's NAND image,
  have no fonts (above). Where the end state of a boot was compared, it was the same.
- **Your firmware, your responsibility.** Check that you have the right to use the package you give it.

## Export and checks

`scripts/export-release.sh <ref> <out>` writes the release archive from a clean git ref (`.tar.gz` is appended to `<out>` when
it does not end in it). It leaves out QEMU's prebuilt firmware
blobs (`scripts/release-omitted.list`), writes the tar without a git commit id (the pax global header of `git archive` is dropped),
owned by `root:root`, every member with the mtime of the commit, and checks that before it moves the file into place.
`scripts/check-release.sh <archive-or-dir> [--binary FILE] [options]` checks an archive or an extracted tree. **This default
run is the release check, the one to run before you publish**; `--git-tracked` (the clone check under "Build") is a lighter
checkout check for a git clone, and says so at the end:

- (a) excluded sources, in file names and contents; (b) home paths and user names: the release check counts a user name
  anywhere in our files and symlink targets, case-insensitive, so hits on ordinary words are expected; read each: a real
  leak is a path, an e-mail or a sign-off. A checkout check (`--git-tracked`) counts it only as a path component or as
  `name@` and lists a whole-word match in our text files as information (`--user-substring` makes it count the name
  anywhere). In the release check a home path, the Mac user-folder prefix and `name@` fail in every file, and in a file that
  is byte for byte QEMU's or the project's only a bare user name is shown as information; a checkout check shows any match
  in such a file as information; (c) firmware,
  NAND, snapshot, dump and frame files, any binary that is not a known stock QEMU file, any non-stock file over 1 MiB, any non-UTF-8 text, text-encoded dumps, and
  the omitted `pc-bios/` blobs (they must not be present); (d) the SPDX line on our whole-file entries; (e) no `.git`, build
  folders or caches; (f) the required files; (i) every file is accounted for: byte for byte QEMU (a hash per directory in
  `scripts/release-blobs.list`), the bes-qemu project's (a blob id there or a line in `NOTICE-bes-qemu-files.txt`) or ours
  (`scripts/release-ours.list`); a file in no manifest, an edited stock file and a missing stock file fail. With `--git-tracked`, on a
  git clone (a directory, never an archive) the checks read the tracked files only (`git ls-files`), print how many other files
  they left out; every `--git-tracked` run, with or without a listing, ends by saying that this was a checkout check, not a release check;
- (g) a scan of our own lines (whole files and our hunks) for firmware-derived content, decided against `scripts/keep-hits.tsv`,
  the table of the expected hits (path, kind and count, no hit text). It fails on a hit outside the table or above its counts, and it
  prints the table's heading OWNER-PUBLISHED: hardware models and tables written from reading the firmware, listed there (the owner decided on 2026-11-15
  and 2026-11-26 that they are published) and counted, not scrubbed. The scan needs two private inputs, because the firmware is yours: `--prov-scan FILE` (the firmware-name patterns) and
  `--fw-words FILE`, which you make from your own images with `scripts/make-fw-words.py --out FILE IMAGE...`: it stores only hashes
  of the 32-bit words and printable strings of your images. With it, (g) counts every hex literal of 6 or more digits (suffixes
  and comments included) and compares it with those words, and compares string literals and comments with those strings.
  `scripts/gen-keep-table.py` makes the table;
- (h) with `--binary`: a finished binary (above) with no home path or user name in it; the user name is searched by the rule
  of the run: anywhere in the release check, as a path component in a checkout check (as `finish-binary.sh` searches it).

**A run that skipped one of those private inputs prints `INCOMPLETE` and exits with status 2**; `--allow-skip` makes it exit 0 if
everything that could run passed. Exit status 1 is a failed check, 64 a usage error.

`scripts/gen-release-ours.py` regenerates the manifests the checks read. It needs only public inputs: QEMU 8.2.10 (a git
repository that holds commit f671ce1, or an unpacked `qemu-8.2.10.tar.xz` given as `--upstream-dir`) and a checkout of the bes-qemu
project at commit 04ea786 (`--bes-qemu`); if one is missing it says which and how to get it. The committed manifests are enough for
`check-release.sh`. Before you publish anything, run the release check on the archive, with the private inputs of (g) and
`--binary` for any binary you pass on.

## Reporting problems

Report problems and ask questions in the issues of this repository on GitHub. This tree is not QEMU's own repository: the
QEMU project does not handle it, so do not send its problems to QEMU's lists or tracker. Please give the commit you built,
your host system, how you configured it and the command line you ran. Do not attach firmware, run images, NAND or
snapshot files, frames or logs that contain firmware bytes; describe what you saw instead.
