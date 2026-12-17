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
  The firmware package sender (`hw/arm/ours_ota_core.h` and its part of `ours_btc_air.c`, below) carries more of the vendor's application protocol (its firmware update business id 0x09, message types and JSON keys) and ships under the same decision.
- Everything it does is a HARNESS ASSUMPTION: the timing of the model is not the timing of a radio. It is not a Bluetooth stack and not a
  model of the phone app.

## Switching it on

Without `OURS_AIR` the central is off and costs nothing. `OURS_AIR`, `OURS_AIR_LOG` and `OURS_AIR_CENTRAL` are read once, when the air bus is
first used; `OURS_AIR_GATT`, `_SMP`, `_SMP_DIST`, `_LATEBOND` and the `OURS_AIR_APP*` switches are read again at every connection (each CONNECT_IND);
`OURS_AIR_ENC` is read at every connection and again when the firmware answers the feature request; `OURS_AIR_APP_RAWLOG` is read at the first frame
it logs and `OURS_AIR_DROP` at the first connection event. `OURS_AIR_OTA` with its `OURS_AIR_OTA_*` variables and
`OURS_AIR_AMS` with its `OURS_AIR_AMS_*` variables are read and checked once at machine start, before the guest runs.
`OURS_AIR_CONNINT` is read at every connection, `OURS_AIR_DLE` when the glasses send their length request, `OURS_AIR_LLMAX`
whenever the central cuts a PDU, `OURS_AIR_MTU` at every MTU exchange, `OURS_AIR_LOG_DATA_MAX` at the first line of the
air log's PDU lines, and `OURS_AIR_APP_SEND` once, the first time the app client looks for a message to send. It needs the controller core to run
(`btc-real-boot=on`, `-smp 4`) and `OURS_BTC_IPC_HOST=2` as in the start line of `README.md`.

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
| `OURS_AIR_CONNINT=N` | the connection interval in 1.25 ms units, 6 to 24 (default 24); a wait counted in connection events gets shorter in time with it (H110) |
| `OURS_AIR_DLE=1` | answer the glasses' LL_LENGTH_REQ with 251 octets and 2120 us both ways, and send our data PDUs with up to `OURS_AIR_LLMAX` octets (H110) |
| `OURS_AIR_LLMAX=N` | the largest payload of a data PDU the central sends with DLE on, 27 to 251 (default 247, so that payload and MIC fit 251); never more than the glasses' own receive maximum (H110) |
| `OURS_AIR_MTU=N` | the client ATT MTU the central asks for and answers with, 23 to 517 (default 23) (H110) |
| `OURS_AIR_LOG_DATA_MAX=N` | at most N payload bytes in hex per DATA line of the air log (default: all); the log only |
| `OURS_AIR_APP_SEND=FILE` | ordinary app messages the virtual phone sends once after the login (H112); see below |
| `OURS_AIR_OTA=DIR` and `OURS_AIR_OTA_*` | the virtual phone sends the firmware package in DIR (H111, H113); see below |
| `OURS_AIR_AMS=1` and `OURS_AIR_AMS_*` | the central also acts as a GATT server with ANCS and AMS (H109); see below |

A value of `OURS_AIR_CONNINT`, `OURS_AIR_LLMAX` or `OURS_AIR_MTU` outside its range falls back to the default; it does not
stop the run. They are read like C's `strtoul` with base 0: decimal, `0x` hex, and a leading `0` means octal (`024` is 20).

## Link throughput

All off by default; with none of them set the knobs change nothing (H110). H115 to H118 are always on (below). `OURS_AIR_DLE=1` makes the central
accept the glasses' data length request with 251 octets (Core spec Vol 6 Part B 2.4.2.21 and 4.5.10); from then on its own
data PDUs carry up to `OURS_AIR_LLMAX` octets. `OURS_AIR_MTU` sets the ATT MTU the central asks for, and answers a request
with; the ATT MTU in force is the smaller of the two sides, never below 23. The app client then writes MTU - 3 bytes per ATT
Write Command, and with DLE on at most one data PDU per write. An ATT PDU longer than one data PDU goes out as an L2CAP start
fragment and continuations (Core spec Vol 3 Part A 3.1). In the other direction the central puts the glasses' fragmented
L2CAP PDUs back together (H115). The air log's line for the glasses' MTU response ends with the client MTU and the ATT MTU
in force, for example `server MTU 23 (client 23, ATT MTU 23)` (H117).

Limits: the central never sends more than 251 octets per PDU or 517 per ATT PDU. Its queue holds 16 PDUs; an ATT PDU that
does not fit is not sent, and the air log says `HARNESS-ERROR`. A queued PDU leaves the queue only once the guest's receive
ring has taken it (H116). No radio timing is modelled: a larger PDU or a shorter interval only changes how many bytes the
model moves per connection event.

## Ordinary app messages from a file

`OURS_AIR_APP_SEND=FILE` (off by default, H112). One message per line, at most 16, in strictly increasing order of the
first field: `<connection events after the login> <business, hex> <frame type byte, 0 or 1, hex> <payload, lowercase hex>`.
A line that starts with `#` and an empty line are skipped. The login before them is the usual one (`OURS_AIR_APP=1`);
nothing here answers or changes a check of the glasses. A message goes out at the first connection event at or after the
one it names when the central's queue is empty, and with SMP on only once the encryption is up. A message that meets a
link still busy with an earlier frame is not sent, and the air log says so. An unreadable file or a bad line stops the run
with exit 1 when the file is read. Limits: a payload of at most 900 bytes; each message is sent once and never repeated;
the central does not wait for a reply or check it. What a message says is yours to choose and to check.

## Firmware package sender

`OURS_AIR_OTA=DIR` (off by default, H111) makes the virtual phone send the firmware package in DIR over the firmware
update business of the vendor's application protocol, in the order the vendor's phone app uses. It needs `OURS_AIR_APP`
(the app client logs in first). DIR holds the package's own manifest `OtaFileInfo.json`, sent unchanged (at most 60000
bytes, an array of at most 64 objects with `Name` and `Size`), and the files it lists, each with its listed size. A
manifest with more than 64 entries is refused with the same message as a malformed one. Without `OURS_AIR` the sender
is checked at start but never runs: nothing reports it.

| Variable | Meaning |
|---|---|
| `OURS_AIR_OTA_VERSION=TEXT` | required: the version the phone names when the glasses ask for it (no `"` or `\`) |
| `OURS_AIR_OTA_SIZE=N` | required: the package's byte count, sent in the size query |
| `OURS_AIR_OTA_MODE=N` | the mode query's value (default 2; `0` also means 2) |
| `OURS_AIR_OTA_QUERIES=1,3,4` | the phone's opening queries, in order; types 1, 2, 3, 4 and 11 are allowed (default 1,3,4) |
| `OURS_AIR_OTA_START=N` | connection events after the login before the first query (default 150) |
| `OURS_AIR_OTA_CUT=N` | stop answering once N payload bytes were served (default 0, never), to test an interrupted transfer |
| `OURS_AIR_OTA_AGAIN=MS` | from virtual time MS on, send the package once more if the glasses then report another version (H113; default off) |
| `OURS_AIR_OTA_LOG=FILE` | one line per sender event, virtual ms first (also copied into the air log as `# OTA ...`) |
| `OURS_AIR_OTA_SNAP_DIR=DIR` | writes the NAND model's data bytes (row 0 first, unwritten pages as 0xff) to `DIR/<event>-<ms>.nand` at the events goto-install, cut, error and post-query |
| `OURS_AIR_OTA_SNAP_AT=ms:name,...` | further NAND exports, to `DIR/<name>.nand`, at these virtual times (each above 0): at most 16, in ascending order, plain names (needs `OURS_AIR_OTA_SNAP_DIR`) |

A missing required value, an unreadable or malformed manifest, a listed file that is missing or has another size, a query
type that is not allowed, a negative `OURS_AIR_OTA_AGAIN`, a malformed `OURS_AIR_OTA_SNAP_AT` or an unwritable log stops the
start with exit 1. The NAND exports are files of the run, not boot snapshots.

The sender only answers. The glasses ask for each slice and it serves it from DIR, only for a name in the manifest and only
inside the file; it refuses a request of more than 51,200 bytes, never invents a file and never resends on its own. It stops
when a query gets no answer within 20 virtual seconds or the glasses refuse the size or mode query. After the glasses
announce the install (or after a cut or an error) and connect again, it sends one installed-OS query. With
`OURS_AIR_OTA_AGAIN`, if that answer names another version than `OURS_AIR_OTA_VERSION`, it starts over once from its
opening queries. Whether the glasses accept and install a package is theirs to decide; the sender does not check the
package's content. Check that you have the right to use the package you give it.

`tests/ours/run-ota-test.sh` tests the sender against stub glasses, without the emulator. Given the path of a flash summary
you recorded yourself, it also replays that (`tests/ours/ota_replay_test.py`); none ships with this tree.

## AMS and ANCS server

`OURS_AIR_AMS=1` (off by default, H109; unset, empty or `0` leaves the central's old error answers and logs nothing). The
central then also offers, as a GATT server, Apple's Notification Center Service (ANCS) and Apple Media Service (AMS),
written from Apple's public ANCS and AMS specifications (UUIDs, properties, command and attribute IDs, the Entity Update and
Data Source formats and the 0xA0 to 0xA3 error codes); the ATT PDU layouts are the Core spec's (Vol 3 Part F). The handle
layout, the player, its tracks and every value are ours and synthetic.

| Variable | Meaning |
|---|---|
| `OURS_AIR_AMS_ANCS=0` | leave ANCS out (default `1`: offered) |
| `OURS_AIR_AMS_TRACKS=t\|a\|b\|s;...` | the player's tracks: title, artist, album, duration in seconds; at most 8 (default: four synthetic tracks) |
| `OURS_AIR_AMS_APP=NAME` | the player's name (default EmuPlayer) |
| `OURS_AIR_AMS_RC_LIST=0,1,2,...` | the supported RemoteCommandIDs (default 0,1,2,3,4; `-` for none) |
| `OURS_AIR_AMS_RC_ERR=c:hh,...` | answer Remote Command c with ATT error 0xhh |
| `OURS_AIR_AMS_SCRIPT=ms:act[:arg],...` | the phone's side at virtual times, at most 32 events in time order, each applied at the first connection event at or after its time: `play`, `pause`, `toggle`, `next`, `prev`, `volup`, `voldown`, `track:i` (from 0), `app:name`, `title:text`, `rclist:a/b/c`; `add:uid`, `mod:uid`, `rem:uid` (ANCS notifications, at most 16 live); `ans:ok`, `ans:late/ms`, `ans:never`, `ans:half`, `ans:err` (how Get Notification Attributes is answered from then on) |

A bad value stops the start with exit 1. Limits: the server sizes its own PDUs for an ATT MTU of 23 whatever MTU is in
force, so an Entity Update value carries at most 17 bytes and a longer value goes out cut, with EntityUpdateFlagTruncated;
the whole value can be read through Entity Attribute. Subscriptions are per connection; the player and the notifications
stay across reconnects. A real phone's player, timing and notifications are not modelled.

## Encryption start

When the central starts the encryption itself (the STK path, after its LL_ENC_REQ) and until the peripheral's
LL_START_ENC_RSP or a reject, it sends only Empty PDUs, LL_TERMINATE_IND and the PDUs the procedure needs, as the Core spec
(version 7.0, Vol 6 Part B 5.1.3.1.1) requires; other queued PDUs wait in order (H118). A peripheral that follows 5.1.3.1.3
would otherwise end the link with error 0x3D. On always, no switch.

`tests/ours/run-air-test.sh` covers the link knobs, the reassembly, the queue, the encryption start and the AMS and ANCS
server with synthetic memory.

The start line that reached the menu of a stock release from its package alone is in `README.md` ("Stock launchers need a connected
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
