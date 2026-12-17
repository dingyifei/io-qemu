#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the +d00 restore pulse of hw/arm/best1700_btc_baseband.c, new and old behaviour. exit 0 = pass
cd "$(dirname "$0")" || exit 1
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
# the file under test is copied first, so that its quoted includes find the stand-ins of ./shim before the real headers
cp ../../hw/arm/best1700_btc_baseband.c "$D/baseband_under_test.c" && cp restore_test.c "$D/" || exit 1
${CC:-clang} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -g -O1 \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$D" -Ishim -I../../hw/arm "$D/restore_test.c" -o "$D/t" || { echo BUILD FAILED; exit 1; }
env -u OURS_BTC_RESTORE_DROPS_TIMERS "$D/t" keep || exit 1
OURS_BTC_RESTORE_DROPS_TIMERS=1 "$D/t" drop
