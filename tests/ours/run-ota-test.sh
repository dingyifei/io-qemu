#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests of the virtual phone's firmware sender (hw/arm/ours_ota_core.h), ASan + UBSan, no emulator.
# usage: tests/ours/run-ota-test.sh [<flash summary json>]   exit 0 = pass
# With the argument, also the replay of a flash summary you supply (tests/ours/ota_replay_test.py) against the stub glasses;
# no summary is shipped with this tree.
cd "$(dirname "$0")" || exit 1
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
${CC:-clang} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-function -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I../../hw/arm ota_test.c -o "$D/ota_test" || { echo BUILD FAILED; exit 1; }
"$D/ota_test" || exit 1
if [ -n "${1:-}" ]; then python3 -I ota_replay_test.py "$D/ota_test" "$1" || exit 1; fi
