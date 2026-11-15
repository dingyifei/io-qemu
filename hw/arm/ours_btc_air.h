/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-btc-air: virtual air bus for the stock BLE controller (B0). Shipped by the owner's decision, see docs/central.md. */
#ifndef OURS_BTC_AIR_H
#define OURS_BTC_AIR_H

#include "qemu/osdep.h"

/* Kept so the machine init has one place that validates OURS_AIR; with the central shipped nothing is
 * rejected (OURS_AIR is the switch, see docs/central.md). */
void ours_air_check_env(void);

/* True when OURS_AIR is set (the whole B0 path is inert otherwise). */
bool ours_air_enabled(void);

/*
 * The firmware kicked event-table entry `idx` (A+0x110 = idx | 1<<31) and the model reached the
 * entry's run time.  Decode the legacy advertising activity the entry points at (CS, TX descriptor,
 * payload) from the exchange memory `em` (EM-A, em_size bytes, ET at byte offset et_off) and put the
 * PDU(s) on the air bus (log file $OURS_AIR_LOG).  Returns false when the entry is not a legacy
 * advertising activity the model understands (nothing is invented: it is logged and skipped).
 */
bool ours_air_adv_event(const uint8_t *em, size_t em_size, uint32_t et_off, unsigned idx,
                        int64_t virtual_ns, unsigned *pdu_type);

/*
 * B1: our own synthetic virtual central (obviously synthetic addresses/keys, host only, HARNESS
 * ASSUMPTION).  OURS_AIR_CENTRAL=<n> connects to the first connectable ADV_IND after n advertising
 * events (default: never).  All structure offsets are from our static analysis of the stock
 * controller; everything the central says follows the Core spec
 * where the image does not decide.
 */
bool ours_air_central_enabled(void);
bool ours_air_conn_active(void);
/* Count one decoded advertising event; true when the central should connect now. */
bool ours_air_central_connect_due(unsigned adv_pdu_type, int64_t now_ns);
/* Write a CONNECT_IND into RX ring slot *ridx (EM-A+0x1810+0x20*i); needs the firmware's buffer in +0x14. */
bool ours_air_connect(uint8_t *em, size_t em_size, unsigned *ridx, int64_t now_ns, uint32_t slot,
                      uint32_t fine);
/* Nominal anchor (virtual ns) of the next connection event at or after run_ns, and the ET run time. */
int64_t ours_air_conn_next_anchor(int64_t kick_ns);
/* Run one connection event (ET entry idx): consume the peripheral's queued TX descriptors, deliver the
 * central's PDU into RX ring slot *ridx.  Returns false if the entry is not our connection. */
bool ours_air_conn_event(uint8_t *em, size_t em_size, uint32_t et_off, unsigned idx, unsigned *ridx,
                         int64_t anchor_ns, uint32_t slot, uint32_t fine, int64_t now_ns);
/* The connection state the model needs: is `cs` (EM byte offset) the connection CS, interval in ns. */
bool ours_air_conn_owns_cs(uint32_t cs);
/* Diagnostics: log a kick of a connection ET entry with its own clock next to the model clock. */
void ours_air_kick_note(const uint8_t *em, size_t em_size, uint32_t et_off, unsigned idx, int64_t now_ns,
                        uint32_t now_slot, uint32_t now_fine);
bool ours_air_silent(void);
void ours_air_silent_event(int64_t now_ns);
#endif
