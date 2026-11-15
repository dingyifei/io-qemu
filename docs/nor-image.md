<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# The NOR image

The application core's flash content comes from the images the image builder writes from
your own OTA package (`tools/image/README.md`).  Nothing in this repository places bytes at a
firmware address.

## Machine property `nor-image`

`-machine miband-best1700,nor-image=FILE` loads FILE into the application core's flash from
offset 0.  The builder's `nor-full.bin` is the whole chip: every placed range, the entry shim
included, erased bytes (0xff) elsewhere.  `machine-properties.txt` in the builder's output
folder holds the other machine properties that go with it.

| | |
|---|---|
| Default | unset |
| Unset | the flash starts erased (0xff) and `-kernel FILE` is required, as before; `tee-image` places the entry shim when `secure-boot` is on |
| Set | the file is read at start; a file that cannot be read is a fatal error naming the file, and one larger than the 16 MiB flash window is a fatal error too.  `-kernel` is then optional; if both are given the kernel file is laid over the image at `ap-code-offset`.  With `secure-boot=on` the entry shim is taken from the image and `tee-image` is not needed (the boot vector must still lie in the slot below the application image).  With `secure-boot` off the boot-ROM return stubs are not written over the image |
| In the snapshot key | the image bytes (as every other loaded image) |

## Erased flash after the window: `nor.tail_size`

Some guest code copies more bytes from a flash slot than the chip holds.  Without a model
of the hardware behind that address, the machine can map a read-only window of erased bytes
(0xff) directly after the end of the 16 MiB window, in the non-cached view.  The size is the
profile key `nor.tail_size` (`docs/fwprofile.md`); how far the copy runs is in the guest's bus
fault log.  Unset, nothing is mapped and the read is rejected by the bus.  The emulator prints one
`ours-nor-tail` line with the place and the size.  The bytes are invented (erased flash);
say so whenever a result depends on them.

`nor.chip_size`, when the profile has it, is checked: a chip larger than the window the machine
maps is a fatal error.
