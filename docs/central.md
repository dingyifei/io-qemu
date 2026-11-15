<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# The virtual Bluetooth LE central

A stock launcher that waits for a phone stays on its pairing screen until a phone has bonded with the glasses and connected. The virtual
central plays the phone's side of that link inside the emulator: it connects to the emulated controller, pairs, speaks the vendor's
application protocol far enough to be accepted, and then the launcher shows its menu.

## What it is, and why it is here

- It is a test harness of ours (`hw/arm/ours_btc_air.c` and `.h`, which call `ours_sha256.[ch]` and `ours_le_ccm.[ch]`). It is GPL-2.0-or-later like
  our other files (`NOTICE`, sections 2 and 4a). It contains no firmware image, no vendor document and no code of a vendor app; its device
  addresses, pairing keys and times are synthetic.
- It implements an application protocol and a memory layout that we observed in the stock firmware of a device and in the vendor's own phone
  app, for interoperability with that firmware. It holds what was learned, and that includes protocol constants of the vendor's application
  protocol: one fixed 16-byte constant (the secret that the protocol's SHA-256 proof is computed with, `app_S` in `ours_btc_air.c`) and the
  service and characteristic UUIDs of that protocol. They are shipped on purpose, by the owner's decision below.
- **It is published by the explicit decision of the owner of this tree (2026-11-15).** The owner waived, for this component, the rule that
  firmware-derived content is kept out of the release. `scripts/keep-hits.tsv` marks the hits of the firmware scan in it with the reason
  OWNER-WAIVED (central, 2026-11-15). The decision does not extend to anything else.
- Everything it does is a HARNESS ASSUMPTION: the timing of the model is not the timing of a radio. It is not a Bluetooth stack and not a
  model of the phone app.

## Switching it on

Without `OURS_AIR` the central is off and costs nothing. `OURS_AIR`, `OURS_AIR_LOG` and `OURS_AIR_CENTRAL` are read once, when the air bus is
first used; `OURS_AIR_GATT`, `_SMP`, `_SMP_DIST`, `_LATEBOND` and the `OURS_AIR_APP*` switches are read again at every connection (each CONNECT_IND);
`OURS_AIR_ENC` is read at every connection and again when the firmware answers the feature request; `OURS_AIR_APP_RAWLOG` is read at the first frame
it logs and `OURS_AIR_DROP` at the first connection event. It needs the controller core to run
(`btc-real-boot=on`, `-smp 4`) and `OURS_BTC_IPC_HOST=2` as in the start line of `README-io-qemu.md`.

| Variable | Meaning |
|---|---|
| `OURS_AIR=1` | the virtual air bus: the controller's advertising packets are decoded and logged |
| `OURS_AIR_LOG=FILE` | the air log (tab separated: sequence, virtual ns, event, channel, access address, CRC init, type, txadd, rxadd, length, payload) |
| `OURS_AIR_CENTRAL=N` | the virtual central connects to the first connectable advertisement after N advertising events (the run that checked this release used 15) |
| `OURS_AIR_GATT=1` | discover the services of the glasses over ATT/GATT |
| `OURS_AIR_SMP=1` | LE legacy "Just Works" pairing with the central as initiator; `OURS_AIR_SMP_DIST=1` also distributes our keys; `OURS_AIR_ENC=1` only logs the start of encryption |
| `OURS_AIR_LATEBOND=1` | the app exchange (version, proof) comes before the create-bond write |
| `OURS_AIR_APP=1` | the application protocol client: version request and proof, then the options below |
| `OURS_AIR_APP_CREATEBOND=1` | write the create-bond request that makes the launcher leave its pairing screen |
| `OURS_AIR_APP_BONDQ=1` | one bond query frame |
| `OURS_AIR_APP_SYNCTIME=1` | answer every sync-time request with a synthetic time (2000-01-01 plus virtual seconds, never the host clock) |
| `OURS_AIR_APP_ACKPROBE`, `_REQGEN`, `_SYSLOGREQ=1\|2`, `_DASHUPD=0..2`, `_DASHW=...`, `_RAWLOG=FILE` | read-only probes and a frame log; see the comments in `ours_btc_air.c` |
| `OURS_AIR_DROP=N` | after N connection events the central goes silent, to exercise the controller's link-loss path |

The start line that reached the menu of a stock release from its package alone is in `README-io-qemu.md` ("Stock launchers need a connected
phone"); the scenario that presses the knob and the crown is `docs/stock-menu.scn` (images with fonts) or
`docs/stock-menu-nofont.scn` (a package alone, no fonts: one more crown press; the README says why).

## Limits

- It was written against the stock controller firmware and launcher of the releases this tree was checked with. Another release may use another
  layout; then the central logs what it could not decode and does nothing (it never invents a packet).
- It reads the exchange memory that the guest firmware writes, so it treats every offset, length and slot number there as untrusted: a malformed entry
  (a connection structure off the slot grid or outside the memory, a descriptor or payload pointer past the end, a PDU over its limit, a frame too short
  for its flags) makes it skip that event or PDU; it does not abort the emulator. With `OURS_AIR_LOG` it says so in the air log for a connection structure that is
  not a slot of the layout or lies outside the memory (the first few times) and for a transmit descriptor with a length or payload pointer outside the
  limits; a malformed descriptor is dropped but still marked as sent. Rejections on the advertising path and in the ring writer are reported only
  with `-d unimp`.
  `tests/ours/run-air-test.sh` feeds it such memory and hostile PDUs under address and undefined-behaviour checking.
- Whether it works for your firmware is not established until you run it. Check that you have the right to use the package you give the emulator.
