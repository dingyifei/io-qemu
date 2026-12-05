#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Finish a built emulator binary before you share it: remove the debug map, sign it again, check it for your home path and user name.
# usage: scripts/finish-binary.sh [--user-substring] <path to qemu-system-arm>   (the file is changed in place; keep a copy if you want the unfinished one)
#
# Why: the macOS linker keeps the absolute paths of the object files in the debug map of the symbol table (stab entries). The compiler
# options -ffile-prefix-map and the like do not reach them, so a binary that was only built still holds your home directory and user name.
#   1. strip -S         removes the debug map (the stab entries); the code and the normal symbols stay.
#   2. codesign -s - --force   signs again with an ad-hoc signature; macOS refuses to run a changed arm64 binary without one.
#      (On a system that has no codesign this step is skipped.)
#   3. scans the whole file for your home directory, the Mac user-folder prefix and your user name. Any hit: exit status 1.
#      The user name is searched as a path component (right after a / or \, not followed by a letter or digit), where a
#      build leaves it; a name that is also an ordinary word ("root", "builder") then does not match the binary's own text,
#      which holds such words many times. --user-substring searches it anywhere in the file, case-insensitive (the earlier rule).
# On macOS this step is required before you pass the binary to anybody: scripts/check-release.sh <dir> --binary FILE (check h) accepts
# only a finished binary. Its release check (an archive, or a directory without --git-tracked) counts the user name anywhere in the
# binary; its checkout check (--git-tracked) uses the path-component rule of this script. Nothing is sent anywhere and nothing but
# the named file is changed.
# Exit status: 0 finished and clean, 1 a path or name is still in the file or a step failed, 2 usage error.
set -euo pipefail
substr=0
if [ "${1:-}" = "--user-substring" ]; then substr=1; shift; fi
[ $# -eq 1 ] || { sed -n '3,4p' "$0" >&2; exit 2; }
bin=$1
[ -f "$bin" ] || { echo "not a file: $bin" >&2; exit 2; }
[ -w "$bin" ] || { echo "not writable (the built binary is usually read-write; a copy with mode 555 needs chmod u+w): $bin" >&2; exit 2; }

echo "finish-binary: strip -S $bin"
strip -S "$bin"
if command -v codesign >/dev/null 2>&1; then
  echo "finish-binary: codesign -s - --force $bin"
  codesign -s - --force "$bin"
  codesign --verify --strict "$bin"
else
  echo "finish-binary: codesign not found, signing skipped (only macOS needs it)"
fi

# the home path and the user name must not be in the file; the user-folder prefix is written in two pieces so that this script does not hold it
python3 -I - "$bin" "$HOME" "$(id -un)" "$substr" <<'PY'
import re, sys
path, home, user, substr = sys.argv[1:5]
data = open(path, 'rb').read()
macprefix = b'/Use' + b'rs/'
hits = {'home path': data.count(home.encode()) if home not in ('', '/') else 0,
        'user-folder prefix': data.count(macprefix)}
if len(user) >= 4:
    if substr == '1':
        rx = re.compile(re.escape(user.encode()), re.I)
    else:
        rx = re.compile(rb'(?<=[/\\])' + re.escape(user.encode()) + rb'(?![A-Za-z0-9])', re.I)
    hits['user name'] = len(rx.findall(data))
    print('finish-binary: user name searched ' + ('anywhere (--user-substring)' if substr == '1' else 'as a path component (after / or \\)'))
else:
    print('finish-binary: user name shorter than 4 characters, not searched')
bad = {k: v for k, v in hits.items() if v}
if bad:
    print('finish-binary: FAILED, still in the file: ' + ', '.join('%s %d' % kv for kv in sorted(bad.items())))
    sys.exit(1)
print('finish-binary: home path 0, user-folder prefix 0, user name 0 in the whole file')
PY
echo "finish-binary: done: $bin"
shasum -a 256 "$bin" | cut -c1-16 | sed 's/^/finish-binary: sha256_16 /'
