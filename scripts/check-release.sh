#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Check a release archive (.tar.gz made by scripts/export-release.sh) or an exported directory.
# usage: scripts/check-release.sh <archive-or-dir> [options of check-release.py, e.g. --prov-scan FILE --binary FILE --git-tracked -v]
# An archive is unpacked into a new temporary directory (removed afterwards) and every file of it is checked (--no-git: a .git in
# it fails (e), git is never run on it). A directory is checked whole too. Both are a release check, the one to run before you publish:
# it counts the user name anywhere. With --git-tracked a git clone is checked as its tracked files, with the user name as a path
# component or name@ (git runs with core.fsmonitor and hooks off), and the run says it was a checkout check. Nothing is built.
# Exit status: 0 all checks passed and none skipped (or --allow-skip), 1 a check failed, 2 INCOMPLETE (a scan that needs --prov-scan or
# --fw-words was skipped and --allow-skip is not given), 64 usage error. See scripts/check-release.py for the list of checks.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ $# -ge 1 ] || { sed -n '3,10p' "$0" >&2; exit 64; }
target=$1; shift
tmp=
cleanup() { [ -n "$tmp" ] && rm -rf "$tmp"; return 0; }
trap cleanup EXIT
if [ -d "$target" ]; then
  root=$(cd "$target" && pwd)
elif [ -f "$target" ]; then
  # refuse members with an absolute path or a parent-directory component before unpacking. The member list goes to a file first:
  # with `tar | grep -q` under pipefail, grep leaves at the first match, tar dies of SIGPIPE, and the pipeline reads as "no match".
  tmp=$(mktemp -d "${TMPDIR:-/tmp}/check-release.XXXXXX")
  tar -tzf "$target" > "$tmp.members" || { rm -f "$tmp.members"; echo "cannot read $target" >&2; exit 1; }
  bad=0
  grep -E -q '^/|(^|/)\.\.(/|$)' "$tmp.members" && bad=1
  rm -f "$tmp.members"
  if [ "$bad" = 1 ]; then
    echo "refusing $target: it has absolute or parent-directory member names" >&2; exit 1
  fi
  tar -xzf "$target" -C "$tmp"
  n=$(find "$tmp" -mindepth 1 -maxdepth 1 | wc -l | tr -d ' ')
  if [ "$n" = 1 ] && [ -d "$(find "$tmp" -mindepth 1 -maxdepth 1)" ]; then root=$(find "$tmp" -mindepth 1 -maxdepth 1); else root=$tmp; fi
  echo "archive: $target (sha256 $(shasum -a 256 "$target" | cut -d' ' -f1))"
else
  echo "not a file or directory: $target" >&2; exit 64
fi
nogit=()
[ -n "$tmp" ] && nogit=(--no-git)
rc=0
python3 -I -B "$here/check-release.py" "$root" ${nogit[@]+"${nogit[@]}"} "$@" || rc=$?
exit $rc
