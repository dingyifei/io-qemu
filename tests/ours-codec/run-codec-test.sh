#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of the microphone's chip (hw/arm/ours_codec_mic.h with the real hw/arm/best1700_dma.c), ASan + UBSan, no emulator. Then the
# same test against copies with one behaviour taken out each: every one of them must fail. exit 0 = pass
cd "$(dirname "$0")" || exit 1
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
build() {   # $1 = folder with codec_under_test.h and dma_under_test.c
  cp codec_test.c "$1/" && ${CC:-clang} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare -g -O1 \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$1" -Ishim -I../../hw/arm "$1/codec_test.c" -o "$1/t" 2> "$1/cc.txt"
}
mkdir "$D/ok" && cp ../../hw/arm/ours_codec_mic.h "$D/ok/codec_under_test.h" && cp ../../hw/arm/best1700_dma.c "$D/ok/dma_under_test.c" || exit 1
build "$D/ok" || { cat "$D/ok/cc.txt"; echo BUILD FAILED; exit 1; }
"$D/ok/t" "$D/ok" || exit 1
bad=0; n=0
without() {   # <name> <file: c|d> <text> <replacement>: the text must be there once
  n=$((n + 1)); local m=$D/m$n f=codec_under_test.h
  [ "$2" = d ] && f=dma_under_test.c
  mkdir "$m" && cp "$D/ok/codec_under_test.h" "$D/ok/dma_under_test.c" "$m/" || exit 1
  python3 -I -c 'import sys; p,a,b=sys.argv[1:]; s=open(p).read(); assert s.count(a)==1, (s.count(a), a); open(p,"w").write(s.replace(a,b))' "$m/$f" "$3" "$4" || { echo "without $1: the text to take out is not there once"; bad=1; return; }
  build "$m" || { echo "without $1: does not compile"; head -5 "$m/cc.txt"; bad=1; return; }
  if "$m/t" "$m" > "$m/out.txt" 2>&1; then echo "without $1: NOT NOTICED"; bad=1; else echo "without $1: noticed ($(grep -m1 -oE 'FAILED line [0-9]+: .{0,70}|ERROR: AddressSanitizer: [a-z-]+|runtime error: .{0,50}|Assertion .{0,60}' "$m/out.txt"))"; fi
}
without 'the switch-on' c 'ours_codec_start("");' ';'
without 'the switch-off' c 'ours_codec_stop("");' ';'
without 'a new count at each open' c 'ours_codec.t0 = ours_codec_now();' ''
without 'the call at the end of a block' c 'static void ours_codec_due(void *opaque)
{
    best1700_dma_kick(ours_codec.dma);' 'static void ours_codec_due(void *opaque)
{'
without 'the right pace (1 sample in 32000 too many)' c 'ours_codec.rate * ours_codec.channels;' 'ours_codec.rate * ours_codec.channels + 1;'
without 'the rest of a rounding carried over' c 'due = ours_codec.t0 + muldiv64(ours_codec.gone + beats,' 'due = now + muldiv64(beats,'
without 'the channel count' c 'ctpop32(ours_codec.reg[OURS_CODEC_CTL2 / 4] & 0x1fe)' '1'
without 'the loss of samples nobody takes' c 'have > OURS_CODEC_FIFO) {' 'false) {'
without 'the stop at a reset' c 'ours_codec_stop(" (reset)");' ';'
without 'registers cleared at a reset' c 'memset(ours_codec.reg, 0, sizeof(ours_codec.reg));' ''
without 'narrow accesses' c '.valid.min_access_size = 1,' '.valid.min_access_size = 4,'
without 'room for the filter tables' c '#define OURS_CODEC_SIZE 0x8000u' '#define OURS_CODEC_SIZE 0x1000u'
without 'the file samples' c 'ours_codec.file[frame] : 0' '0 : 0'
without 'the DMA question only for running channels' d '|| (config & DMA_HALT)) {' ') {'
[ $bad = 0 ] && echo "codec microphone, behaviours taken out: $n of $n noticed" || exit 1
