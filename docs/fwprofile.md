<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Firmware profile

The emulator does not carry values that belong to one firmware release.  A few model
behaviours need such a value (where a guest keeps a status table, which window a guest
expects to be backed by memory).  You supply them in a small JSON file, the *firmware
profile*, and name it in the environment variable `OURS_FW_PROFILE`.

The image builder tool writes the profile next to the images it builds from your own OTA
package, and a template for the values only you can supply (see "Where the values come from").
You can also write one by hand.  Nothing in this repository contains a firmware
image.  The register-level models in `hw/arm` were written from observing how a guest uses the
hardware; the files and symbols concerned are listed in `scripts/keep-hits.tsv` under OWNER-PUBLISHED
(published by the owner's decisions of 2026-11-15 and, for the chip models, 2026-11-26).  Values that
belong to one firmware release come from the profile, not from the source.

## Behaviour

* `OURS_FW_PROFILE` unset: there is no profile.  Every feature that needs a value stays
  off (the key table below says what "off" means for each key).
* `OURS_FW_PROFILE` set to a file that cannot be read or parsed: the emulator exits at start
  with a message that names the file and the byte position of the problem.
* A feature that is switched on by the user (an environment variable such as
  `OURS_IMU_SAMPLES`) and needs a key that the profile does not contain exits at start
  with a message that names the feature and the key.
* A key is read the way its row in the table below says.  A single-value key given as an array of
  more than one integer, a list longer than the row allows, a pairs key with an odd number of
  integers, and a pairs key with more pairs than the row allows are all errors at start that name the key;
  nothing is dropped silently.

## File format

One JSON object.  Keys are short names made of `a-z`, `0-9`, `.`, `_` and `-`.  A value is

* a non-negative decimal integer, or
* a string; a number in hexadecimal is written as a string, `"0x40001000"`, or
* an array of such integers and strings (at most 16 elements).

Nested objects, negative numbers, floating point numbers, escapes in strings, duplicate keys
and more than 64 keys are rejected.  The file may be at most 64 KiB.  Unknown keys are
ignored, so one profile can serve several emulator versions.

Example (the values are made up, they belong to no firmware):

```json
{
  "bth.gpio_gate0": "0x40001000",
  "bth.gpio_status_base": ["0x40001010", "0x40001020", "0x40001030"]
}
```

## Where the values come from

The image builder (`tools/image/build_image.py`) writes two files next to the images it builds
from your own package:

* `fw-profile.json`: the profile.  It holds the keys the builder can derive from the structure
  of the package (the partition table, the entry stub, sizes) and any key you gave in the
  builder's config file under `fw_profile`.  It is usable as it is.
* `fw-profile.template.json`: a template for the keys only you can supply.  Every value reads
  `"FILL-IN"`.  Copy the lines you need into your profile and replace the marker.  A key that
  still reads `FILL-IN` when the emulator starts is reported once by name; a feature that needs
  it stays off or stops with a message that says the key is not filled in.

## Keys written by the builder (derived from the package)

| Key | Value | Used by the emulator |
|---|---|---|
| `nor.chip_size` | bytes | checked at start: a chip larger than the 16 MiB window the machine maps is a fatal error (the image cannot fit) |
| `nor.unit` | bytes | not used by the emulator; the program unit of the partition table |
| `nor.kernel_offset` | bytes | not used by the emulator; the offset of the application image in the NOR |
| `nor.shim_offset` | bytes | not used by the emulator; the offset of the generated entry shim (only with `boot.shim_offset` in the config) |
| `nor.image_size` | bytes | not used by the emulator; the size of `nor-full.bin` |
| `nor.part.<name>` | offset, size | not used by the emulator; one pair for each row of the partition table (name in lower case) |
| `boot.entry` | address | not used by the emulator; the entry literal decoded from the application image (the `ap-entry` machine property carries the same value) |
| `nand.page_size`, `nand.block_size`, `nand.total_blocks` | integers | not used by the emulator; the geometry of the NAND image |

The keys that the emulator does not use are there for tools and for you: they make a build
self-describing, and a later emulator version may read them.

## Keys only you can supply (listed in the template)

| Key | Value | Used when | Without it | Why the builder cannot know |
|---|---|---|---|---|
| `nor.tail_size` | bytes | always: a read-only window of erased flash (0xff) is mapped directly after the end of the 16 MiB flash window, in the non-cached view (flash base + 0x20000000 + 16 MiB), and the emulator prints one `ours-nor-tail` line with its place and size | nothing is mapped; a read past the window is rejected by the bus | how far a guest copy runs past the end of the flash is a property of the guest's own code, seen as a bus fault in the log; the package does not say |
| `bth.gpio_status_base` | three addresses | `OURS_IMU_SAMPLES` is set and the BTH core boots from its own image: the BTH core reads the per-bank GPIO interrupt status words of banks 6, 7 and 8 at these addresses instead of at the AP's | fatal error naming the key | the BTH image keeps these addresses in a table of its own code; the builder does not decode code images |
| `bth.gpio_gate0` | one address | same: where the guest finds the interrupt gate word of GPIO region 3 | fatal error naming the key | same |
| `btc.regstub` | pairs: base, size, base, size, ... (up to 8) | the machine runs the BTC core (`btc-real-boot=on`): each pair becomes a flat read-back register file in the controller's address space.  `OURS_REGSTUB_BTC="base:size,..."`, when set, replaces this key | no stub is created | which register blocks the controller firmware touches is learned by running it |
| `btc.selfclear` | pairs: word address, bit, ... (up to 8 pairs: a key holds at most 16 integers) | a stub made from `btc.regstub` or `OURS_REGSTUB_BTC` exists: that bit reads back clear right after the guest writes its word (a command bit that "completes instantly").  `OURS_SELFCLEAR="addr:bit,..."`, when set, replaces this key | no bit self-clears | same |
| `dma2.base` | one address | `OURS_DMA2=1`: the base of the third DMA instance of the application core (H88 in `docs/scenarios.md`).  It must lie in the system peripheral window of that core (`BEST1700_SYS_PERIPH_BASE` and `_SIZE` in `hw/arm/best1700.c`), be aligned to the instance size (`BEST1700_DMA_SIZE`) and not be the base of DMA0 or DMA1 | fatal error naming the key | which DMA instance a guest uses, and where, is in the guest's own driver tables; the builder does not decode code images |
| `dma2.irq` | one integer | same: the interrupt line of that instance on the application core, below 128 and not the line of DMA0 or DMA1 | fatal error naming the key | same |
| `boot_remap.start`, `boot_remap.end`, `boot_remap.target` | one flash offset each | `OURS_BOOT_REMAP=1` (H91 in `docs/scenarios.md`): window 0 of the NOR remap model is set to start..end (inclusive) reading target.. after every reset. start, end + 1 and target must be 4 KiB aligned, start at most end, and both ranges inside the 16 MiB flash | fatal error naming the key | whether a boot ROM or loader turns a remap on before the guest runs, and which, is not in the package |
| `boot_remap.if_offset`, `boot_remap.if_value` | a 4-aligned flash offset and a 32-bit word | same: the preset is applied only when the NOR word at that offset holds that value. Give both or neither; with `OURS_BOOT_REMAP=1` a key that is present but not a number (`FILL-IN` included) is a fatal error naming the key | the preset is applied after every reset | the condition such a loader checks, if any, is not in the package |
| `chip_reset.inject_clear` | one 32-bit mask | `OURS_CHIP_RESET=1` and an injected reset with bits (an `OURS_CHIP_RESET_INJECT` entry `<ms>:<hex bits>` or the scenario action `chip-reset bits <v>`, bits not 0; H90 in `docs/scenarios.md`): after the entry's bits are ORed into the boot-mode word of the application core, these bits are cleared. An entry or action with bits 0, plain `chip-reset` and `z` entries do not use it. With `OURS_CHIP_RESET=1` a value wider than 32 bits, or one that is not a number (`FILL-IN` included), is a fatal error naming the key | no bit is cleared | which bits of that word a guest's own code clears when it sets a mode is a property of the guest; the package does not say |

An address in a value is written as a string, `"0x40001000"` (a made-up value), or as a decimal integer.

## Environment variables that carry user values

These variables take their values only from you; nothing in this repository supplies one.
Where a profile key exists, the variable replaces it when set.

| Variable | Value | Meaning |
|---|---|---|
| `OURS_REGSTUB_BTC` | `base:size,...` | same as `btc.regstub` |
| `OURS_SELFCLEAR` | `addr:bit,...` | same as `btc.selfclear` |
| `OURS_REGSTUB_EXTRA` | `base:size,...` | more read-back register files in the application core's space, for one run |
| `OURS_PC_SAMPLE_CUR` | `<hex address>[:<hex offset>[:<size>]]` | diagnostics: a pointer word and a field behind it, printed by the PC sampler (README, Diagnostics) |
| `OURS_CHIP_RESET_INJECT` | `<ms>:<hex bits>,...` or `<ms>:z` | times and boot-mode bits of injected resets (README, H90) |
| `OURS_AP_SAVE`, `MIBAND_HCI_MAILBOX_TRACE` | addresses | diagnostics: write guest memory to a file, trace one mailbox table |

## Retired variable

`OURS_FF_PAD` (read-only erased regions at addresses typed on the command line) is gone.  Setting it is a
fatal error that points to `nor.tail_size`.

## Retired keys

`btc.stub_base`, `btc.ram_base`, `btc.ram_size`, `btc.image_base` and `btc.image_size` belonged to
the path that ran without a BTC core and put a register file and two RAM windows into the
application core's space.  That path is gone.  The keys are ignored (unknown keys are), so an old
profile still loads.

## What the profile is not

The profile holds addresses and sizes only.  It does not hold firmware bytes, and no key
changes what a register returns.  Register-level behaviour of the hardware models is part of
the source tree.
