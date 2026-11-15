#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the firmware profile parser (ASan + UBSan).  usage: tests/ours/run-fwprofile-test.sh   exit 0 = pass
cd "$(dirname "$0")" || exit 1
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
${CC:-clang} -std=gnu11 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I../../hw/arm fwprofile_test.c -o "$D/t" || { echo BUILD FAILED; exit 1; }
"$D/t"
