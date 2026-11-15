#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests of the virtual central (hw/arm/ours_btc_air.c): hostile exchange memory (ASan + UBSan), then the known-answer test of its crypto code.
# usage: tests/ours/run-air-test.sh [path of an ours_btc_air.c to test instead of the tree's]   exit 0 = pass
# The file under test is copied into a temporary folder first, so that its quoted includes find the stand-ins of tests/ours/shim
# (qemu/osdep.h and the others) before the real headers. The real ours_btc_air.h, ours_le_ccm and ours_sha256 are used.
cd "$(dirname "$0")" || exit 1
SRC=${1:-../../hw/arm/ours_btc_air.c}
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
cp "$SRC" "$D/air_under_test.c" || exit 1
cp air_test.c "$D/"
${CC:-clang} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -g -O1 \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I"$D" -Ishim -I../../hw/arm "$D/air_test.c" ../../hw/arm/ours_le_ccm.c ../../hw/arm/ours_sha256.c -lm -o "$D/t" || { echo BUILD FAILED; exit 1; }
AIR_TEST_DIR=$D "$D/t" || exit 1
${CC:-clang} -std=gnu11 -Wall -Wextra -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I../../hw/arm kat_test.c ../../hw/arm/ours_le_ccm.c ../../hw/arm/ours_sha256.c -lm -o "$D/kat" || { echo KAT BUILD FAILED; exit 1; }
"$D/kat"
