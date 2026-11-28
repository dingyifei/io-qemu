<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Image builder: run images from your own OTA package

`build_image.py` turns the OTA package you downloaded for your own device into the
images the emulator machine loads.  It uses the Python 3 standard library only.  The
repository contains no firmware, no firmware address and no firmware name: everything
that depends on a release is read from your package, or is a parameter you write in a
small config file.

```
python3 -I tools/image/build_image.py build   --package PKG --out NEWDIR [--config CFG.json]
python3 -I tools/image/build_image.py verify  --package PKG --out NEWDIR
python3 -I tools/image/build_image.py inspect --package PKG [--config CFG.json]
```

`PKG` is the folder or the ZIP file the update service gave you.  It is only read.
`--out` must not exist; the builder never writes anywhere else, and refuses an output
folder inside the package.  Images are written read-only.  Two builds of the same package
and config are byte-identical.

## What it does

1. **Validates every entry** against the manifest: the file must exist, have exactly the
   manifest `Size` and the manifest `Md5`.  A short file ("truncated"), a long file, a wrong
   md5, a missing file, a duplicate name, an unknown burn mode or an unclean path are each
   refused with their own message and code.
2. **Finds the partition tables** in the application image by a structural scan (a run of
   fixed-size records, see `ota_image/fmt.py`).  No offset is typed.  It must find exactly one
   linear table (the NOR flash) and one block table (the NAND flash), or it refuses.
3. **Places the entries.**
   * Burn mode 1 (slot from the table): the row comes from the config, or, when no config
     line exists, from a unique match between a part of the file name and a row name.  A
     row with sibling rows (for example `x` and `x_b`) is never chosen automatically.
   * Burn mode 2 (absolute addresses): each address is mapped to a *window* of the config.
   * Burn mode 3 (NAND resource files): written into a littlefs file system, at the
     manifest `BurnPath`, inside the NAND partition the config names.
   * All placed ranges are checked for overlap, and for fitting their row and window.
4. **Generates the entry shim** from the entry stub of the application image: the
   builder decodes the `ldr Rt,[pc,#n]; bx Rt` pair found in the first bytes of the image,
   reads the literal the `ldr` points at, and writes a 12-byte stand-in boot stub that loads
   the same literal.  The stub position, the register and the literal position are read from
   the image (they differ between images); the builder fails closed if the pair is missing,
   occurs twice, or the literal has the Thumb bit clear.
5. **Stamp step** (optional, labelled): writes one configured word over the blank first
   word of the listed images.  This is a workaround for a firmware-side behaviour whose
   writer on real hardware is not established; the step is named in the report and each
   stamped word is listed with its offset.
6. **Factory data** is blank (erased) unless you pass `--factory-blob`.  **Fonts** are
   not part of the package: pass `--font-dir` to put files you supply at the root of a
   NAND partition; the report labels them as a user input.
7. **Same-release checks.**  `--nand-image FILE` takes an existing NAND image and refuses it
   unless the file system in the resource partition holds exactly this package's files.
   `--nand-package PKG2` takes the NAND file set from a second package and refuses it unless
   it is the same set.

## Outputs

| File | Content |
|---|---|
| `nor-full.bin` | the whole main NOR chip from offset 0: every placed range (including the entry shim), erased bytes (0xff) elsewhere.  Load it with the machine property `nor-image=nor-full.bin`; no `-kernel` and no `tee-image` are needed |
| `nor.bin` | main NOR image from the start of the entry image's row to the last placed byte; load it as the kernel image at that offset (the older way, still supported) |
| `nor-low.bin` | ranges below that offset (only `nor-image` loads them) |
| `<window>.bin` | one image per other window of the config, from window offset 0 |
| `<name>.bin` | stand-alone copies named in the config (`standalone`), stamped when listed |
| `tee-shim.bin` | the 12-byte entry shim (only with `boot.shim_offset`) |
| `nand/nand-data.img` | flat NAND image of data pages (the emulator synthesises the spare area) |
| `build-report.json` | entries with offset, size, md5, stamped words and their offsets, steps, tables, open questions, image hashes |
| `image-profile.json` | machine properties the builder could derive (below) and the partition layout |
| `fw-profile.json` | the firmware profile read by the emulator (`docs/fwprofile.md`): the keys derived from the package structure plus the config's `fw_profile` keys (the config wins) |
| `fw-profile.template.json` | a template, not a profile: the keys only you can supply, each reading `FILL-IN`, each with a one-line note.  The emulator reports a key that still reads `FILL-IN` |
| `machine-properties.txt` | one line, the `machine_properties` below as `key=value,key=value`: append it to `-machine miband-best1700,` |

`image-profile.json` keys (`nor-image` is added when `nor-full.bin` is written, `cp-image`, `cp-flash-base`, `cp-code-offset` and `bth-image` come from the config's `cores`): `profile_format`, `package.{label,manifest_sha256}`,
`nor.{chip_size,unit,kernel_image,kernel_offset,partitions[]}`,
`nand.{image,page_size,block_size,total_blocks,resource_partition,partitions[]}`,
`boot.{entry_file,entry_literal,entry_stub_offset,entry_literal_offset,register,shim_offset}`,
`images[]`, `stamped_words[]` and `machine_properties` (emulator `-machine` property names:
`ap-code-offset`, `ap-entry`, `ap-flash-base`, `tee-image`, `tee-code-offset`, `tee-flash-base`,
`tee-entry`, `boot-pc`, `secure-boot`; a property appears only when its inputs were given).

## Config file

JSON; numbers are integers or strings such as `"0x1000"`; unknown keys are refused.

```json
{
  "config_version": 1,
  "geometry": {"nor_unit": 512, "nand_page": 2048, "nand_block_pages": 64, "nand_blocks": null},
  "tables": {"source_file": null},
  "auto_slots": true,
  "slots": {
    "<manifest name>": {"partition": "<row of the linear table>"},
    "<manifest name>": {"window": "<window name>", "offset": "0x0"}
  },
  "windows": {
    "nor":   {"base": "<address of the main NOR in the addresses the manifest uses>"},
    "<name>": {"base": "<address>", "size": "<bytes>"}
  },
  "boot": {"entry_file": "<manifest name>", "shim_offset": "<NOR offset below the entry image>", "flash_base": "<address>"},
  "stamp": {"value": "<word>" , "files": ["<manifest name>"]},
  "standalone": {"<output file name>": "<manifest name>"},
  "factory": {"partition": "<row>"},
  "nand": {"resource_partition": "<row of the block table>", "font_partition": "<row>"},
  "fw_profile": {"<key>": "<value>"},
  "cores": {"cp": {"image": "<output file name>", "file": "<manifest name>"}, "bth": {"image": "<output file name>"}}
}
```

* `geometry` defaults are generic flash geometry (512-byte NOR unit, 2 KiB NAND page, 64
  pages per erase block).  The scan checks the tables against them (block alignment,
  contiguity, a power-of-two chip size) and refuses when they do not fit.  The NAND chip size is
  the next power of two at or above the end of the last row unless `nand_blocks` is set.
* `fw_profile` keys are written to `fw-profile.json` as given; a key with the same name as a derived key replaces it.
  A key listed in the template is dropped from the template once you give it here.
* `cores` names the stand-alone images of the other two cores for the machine properties.  `cores.cp.file` is the
  manifest entry placed in the main NOR; the core's flash base is `boot.flash_base` plus that slot's offset
  (so `boot.flash_base` is required).  `cores.bth.image` is any output file.  They only set `cp-image`,
  `cp-flash-base`, `cp-code-offset` and `bth-image`; whether the cores run at all is the machine's `cp-real-boot`,
  `bth-real-boot` and `btc-real-boot`, which you choose.
* `stamp.value` may also be `{"from_entry": "<manifest name>", "offset": 0}`: the word is read
  from your package.
* The window named `nor` is the main NOR; its size comes from the table.  Every other window
  needs a size.
* `boot.flash_base` is optional.  With it the builder also checks that the entry literal lies
  in the image's flash view and derives `tee-entry` / `boot-pc`.
* The shim must end at or below the entry image's offset (a rule of the emulator's secure-boot
  loader).

## The profile keys

`fw-profile.json` carries what follows from the package structure (`nor.chip_size`, `nor.unit`,
`nor.image_size`, `nor.kernel_offset`, `nor.shim_offset`, one `nor.part.<name>` pair for each table row,
`boot.entry`, the NAND geometry).  The template carries what only you can supply, and why:

| Key | Why the builder cannot know it |
|---|---|
| `nor.tail_size` | how far a guest copy runs past the end of the flash is a property of the guest's own code, seen as a bus fault in the log; the package does not state it |
| `bth.gpio_status_base`, `bth.gpio_gate0` | the BTH image keeps these addresses in a table inside its code; the builder does not decode code images |
| `btc.regstub`, `btc.selfclear` | which register blocks the controller firmware touches, and which command bit it expects to clear, is learned by running it |
| `dma2.base`, `dma2.irq` | which DMA instance a guest uses, and where, is in the guest's own driver tables; the builder does not decode code images |
| `boot_remap.start`, `boot_remap.end`, `boot_remap.target`, `boot_remap.if_offset`, `boot_remap.if_value` | whether a boot ROM or loader turns a remap on before the guest runs, which, and under which condition, is not in the package |
| `chip_reset.inject_clear` | which bits of the boot-mode word a guest's own code clears when it sets a mode is a property of the guest; the package does not say |

`docs/fwprofile.md` explains each key and what the emulator does without it.

## Why each fixed value in the source is allowed

`ota_image/fmt.py` lists them: the manifest file name and key names, the meaning of burn modes
1, 2 and 3 and of the address fields `0` and `M` (all part of the package format), the
partition record layout (a 0x74-byte record: 0x68-byte name area, then start, count and a zero
tail word), the Thumb-2 instruction encodings used to read and write the stub, the generic
flash geometry defaults, and the littlefs constants in `ota_image/lfs.py` (public format
specification).  A host test fails if a device-like address appears in the source.

## Refusals (codes)

`E-MANIFEST E-ENTRY-NAME E-ENTRY-MISSING E-SIZE-SHORT E-SIZE-LONG E-MD5 E-BURNMODE E-ADDR
E-TABLE-MISSING E-TABLE-AMBIGUOUS E-TABLE-UNITS E-SLOT-NONE E-SLOT-AMBIGUOUS E-SLOT-FIT E-WINDOW
E-OVERLAP E-SHIM-RANGE E-ENTRY-NOSTUB E-ENTRY-AMBIG E-ENTRY-ARM E-ENTRY-RANGE E-STAMP E-NAND-FIT
E-NAND-IMAGE-MISMATCH E-MIXED-RELEASE E-CONFIG E-OUT-EXISTS E-OUT-INSIDE E-OUT-WRITE E-VERIFY-REPORT`.  Exit status 3.

`E-OUT-EXISTS` and `E-OUT-INSIDE` compare real paths (symbolic links resolved); the output folder may not
exist, may not contain or lie inside the package, and may not lie inside the source tree that holds this tool.
`E-OUT-WRITE`: the output could not be written; the half-written folder is removed. `E-VERIFY-REPORT`:
`verify` could not read a usable `build-report.json`. `verify` reports a missing or short image file as a
problem line that starts with `E-IMAGE-MISSING` or `E-IMAGE-TRUNCATED` (exit status 1).

`verify` checks the image files and the NAND resource partition against the package and the report. It does
not check `fw-profile.json` or `machine-properties.txt`: those are meant to be edited by the user.

## Open points the builder reports instead of deciding

* A burn-mode-2 range that lies inside a partition-table row is placed as the package states,
  and listed under `open_questions` with the row and the byte overlap with that row's files.
* Which row an installer image goes to (when the table has two) is always the config's choice.

## Tests

`python3 -I -m unittest discover -s tests/image` (synthetic packages made from random
bytes).  Optional: `OTAIMAGE_LFS_SRC=<littlefs source folder>` also checks the file system
against the upstream C implementation; `OTAIMAGE_EXPECT_FILE=<json>` checks the derived
tables of a real package against values you wrote down yourself.
