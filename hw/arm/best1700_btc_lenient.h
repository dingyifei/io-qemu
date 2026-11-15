/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours lenient mode for fail-closed BTC/BTH register devices (harness assumption), see ours_regstub.c */
#ifndef BEST1700_BTC_LENIENT_H
#define BEST1700_BTC_LENIENT_H

#include "exec/hwaddr.h"
#include "exec/memattrs.h"

bool ours_lenient_on(const char *dev);
MemTxResult ours_lenient_access(const char *dev, hwaddr off, bool write,
                                uint64_t value);
MemTxResult ours_lenient_rd_site(const char *dev, hwaddr off, uint64_t *value,
                                 MemTxResult r);

#endif
