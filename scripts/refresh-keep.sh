#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Bring the manifests and the KEEP table in line with the tree after the sources changed: the one command to run after a merge.
# usage: scripts/refresh-keep.sh --bes-qemu DIR --fw-words FILE --prov-scan FILE [--upstream-dir DIR] [--measure-tree DIR]
#                                [--hits FILE]... [--open FILE]... [--drop FILE]
#   --bes-qemu, --upstream-dir   inputs of scripts/gen-release-ours.py (public; see its help)
#   --fw-words, --prov-scan      the private inputs of check (g): a words file made from your own images with scripts/make-fw-words.py,
#                                and the provenance scan script that holds the firmware-name patterns
#   --measure-tree DIR           measure the symbols of the OWNER-PUBLISHED list in that tree (default: this tree)
#   --hits, --open, --drop       passed to scripts/gen-keep-table.py (reason classes for new rows, the symbol lists, symbols to leave out)
# Steps: (1) regenerate the manifests; (2) scan with check (g) of scripts/check-release.py and write the hits; (3) rebuild
# scripts/keep-hits.tsv from that scan (a row that no earlier row or --hits file explains gets the reason "LISTED BY COUNT, NOT YET
# READ": read it); (4) regenerate the manifests again (keep-hits.tsv is one of our files). Steps 2 to 4 are repeated until nothing changes
# (at most 4 rounds). The files are changed in place and nothing is committed: read `git diff`, then commit.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd); tree=$(cd "$here/.." && pwd)
bes=; up=; fw=; prov=; measure=$tree; hits=(); opens=(); drop=()
while [ $# -gt 0 ]; do
  case "$1" in
    --bes-qemu) bes=$2; shift 2;;
    --upstream-dir) up=$2; shift 2;;
    --fw-words) fw=$2; shift 2;;
    --prov-scan) prov=$2; shift 2;;
    --measure-tree) measure=$2; shift 2;;
    --hits) hits+=(--hits "$2"); shift 2;;
    --open) opens+=(--open "$2"); shift 2;;
    --drop) drop=(--drop "$2"); shift 2;;
    *) sed -n '3,15p' "$0" >&2; exit 64;;
  esac
done
{ [ -n "$bes" ] && [ -n "$fw" ] && [ -n "$prov" ]; } || { sed -n '3,6p' "$0" >&2; exit 64; }
cd "$tree"
gen=(python3 -I -B scripts/gen-release-ours.py --bes-qemu "$bes"); [ -n "$up" ] && gen+=(--upstream-dir "$up")
tmp=$(mktemp "${TMPDIR:-/tmp}/refresh-keep.XXXXXX"); trap 'rm -f "$tmp"' EXIT
"${gen[@]}" | tail -2
for round in 1 2 3 4; do
  before=$(cat scripts/keep-hits.tsv scripts/release-ours.list | shasum -a 256)
  python3 -I -B scripts/check-release.py . --prov-scan "$prov" --fw-words "$fw" --emit-hits "$tmp" > /dev/null || true
  python3 -I -B scripts/gen-keep-table.py --scan "$tmp" --tree "$measure" ${hits[@]+"${hits[@]}"} ${opens[@]+"${opens[@]}"} ${drop[@]+"${drop[@]}"}
  "${gen[@]}" | tail -1
  after=$(cat scripts/keep-hits.tsv scripts/release-ours.list | shasum -a 256)
  [ "$before" = "$after" ] && { echo "refresh-keep: nothing changed in round $round"; break; }
done
echo "refresh-keep: done; read the diff (git diff --stat), look for rows whose reason is NOT YET READ, then commit"
