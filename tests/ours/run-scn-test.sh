#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the scenario parser and trigger engine (ASan + UBSan).  usage: tests/ours/run-scn-test.sh   exit 0 = pass
cd "$(dirname "$0")" || exit 1
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
${CC:-clang} -std=gnu11 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I../../hw/arm scn_test.c -o "$D/t" || { echo BUILD FAILED; exit 1; }
"$D/t" ../../docs/scenarios.md
