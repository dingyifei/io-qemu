#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# BUILD GATE: the committed hw/arm/s4_tables.inc and s4_asserts_*.inc must be exactly what gen_all.sh produces from the CURRENT sources.
# A member added to a table-covered struct anywhere (padding included), removed, renamed, moved or resized changes the generator input
# (record layouts, with the full member list), so the regenerated files differ and the gate fails.  Reads the tree, writes nothing into it
# (a scratch dir is used and removed).   usage: check_tables.sh <build dir> [source tree]   exit 0 = tables current, 1 = tables stale
B=${1:-$B}
[ -n "$B" ] || { echo "usage: check_tables.sh <build dir> [source tree]"; exit 2; }
B=$(cd "$B" && pwd)
SRC=${2:-${SRC:-$B/..}}
SRC=$(cd "$SRC" && pwd)
D=$(cd "$(dirname "$0")" && pwd)
TREE=$SRC
SCR=$(mktemp -d "${TMPDIR:-/tmp}/s5gate.XXXXXX") || exit 2
trap 'rm -rf "$SCR"' EXIT
if ! B=$B SRC=$SRC W=$SCR/work TREE=$SCR/tree bash "$D/gen_all.sh" > $SCR/gen.out 2>&1; then
  echo "s4 table gate: the generator failed:"; sed "s#$HOME#~#g" $SCR/gen.out | tail -20; exit 1
fi
for f in $(cd $SCR/tree/hw/arm && ls s4_tables.inc s4_asserts_*.inc; cd $TREE/hw/arm && ls s4_tables.inc s4_asserts_*.inc) ; do echo $f; done | sort -u > $SCR/names
while read f; do
  if ! cmp -s "$SCR/tree/hw/arm/$f" "$TREE/hw/arm/$f"; then echo "s4 table gate: hw/arm/$f differs from what the generator makes from the current sources (or is missing)"; echo STALE >> $SCR/stale; fi
done < $SCR/names
if [ -f $SCR/stale ]; then
  echo "s4 table gate: FAILED. A table-covered struct changed since the tables were generated; regenerate with scripts/s4-tables/gen_all.sh, review the diff, rebuild."; exit 1
fi
echo "s4 table gate: ok ($(grep -c '' $TREE/hw/arm/s4_tables.inc) lines, input $(grep -o 'S4_TABLE_INPUT_SHA256 "[0-9a-f]*"' $TREE/hw/arm/s4_tables.inc | grep -o '[0-9a-f]\{16\}' | head -1))"
exit 0
