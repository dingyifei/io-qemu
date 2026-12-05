#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the release archive from a clean git ref: git archive --prefix=io-qemu/ <ref>, without the prebuilt firmware blobs of QEMU
# (the paths of scripts/release-omitted.list), re-packed by scripts/repack-archive.py into a deterministic .tar.gz.
# usage: scripts/export-release.sh <ref> <out>      (<out> with or without .tar.gz; default ref: HEAD)
# Refuses a dirty working tree (tracked changes or untracked files that are not ignored), a ref that is not a commit,
# and an existing output file. Prints the commit, the sha256 and the size. Never touches the network or any remote.
# The archive carries no git commit id: the pax global header of `git archive` is dropped, every member is owned by root:root,
# every member has the mtime of the commit, and the gzip header has no name and no time. The script verifies that before it
# moves the file into place (the commit id must not occur in the first 1 KiB of the tar stream or anywhere in a tar header;
# the owner of every member is read from the tar headers with Python's tarfile).
# A binary built from the archive is NOT made here: finish it with scripts/finish-binary.sh before you share it.
# Optional: BES_QEMU_SRC=<checkout of the bes-qemu project> makes it also verify that the manifests are current
# (scripts/gen-release-ours.py --check).
set -euo pipefail
ref=${1:-HEAD}; out=${2:-}
[ -n "$out" ] || { echo "usage: $0 <ref> <out>" >&2; exit 2; }
case "$out" in *.tar.gz) ;; *) out=$out.tar.gz ;; esac
cd "$(git rev-parse --show-toplevel)"
# the ref must name a commit (not a tree, blob or tag of a tree)
commit=$(git rev-parse --verify --quiet "$ref^{commit}") || { echo "not a commit: $ref" >&2; exit 1; }
[ "$(git cat-file -t "$commit")" = commit ] || { echo "not a commit: $ref" >&2; exit 1; }
# a clean tree: nothing modified, staged or untracked (ignored files such as build/ do not count)
if [ -n "$(git status --porcelain --untracked-files=all)" ]; then
  echo "refusing: the working tree is not clean:" >&2; git status --short | head -20 >&2; exit 1
fi
if [ -e "$out" ]; then echo "refusing: $out exists" >&2; exit 1; fi
if [ -n "${BES_QEMU_SRC:-}" ]; then
  [ "$(git rev-parse HEAD)" = "$commit" ] || echo "note: the manifest check runs on the checked-out HEAD, not on $ref" >&2
  python3 -I -B scripts/gen-release-ours.py --check --bes-qemu "$BES_QEMU_SRC" >&2 || { echo "refusing: manifests are stale, run scripts/gen-release-ours.py" >&2; exit 1; }
fi
# the paths that are not exported: the prebuilt firmware blobs of QEMU (this machine needs none of them)
omit=$(git show "$commit:scripts/release-omitted.list" | grep -v '^#' | cut -f1)
args=()
while IFS= read -r p; do [ -n "$p" ] && args+=(":(exclude,literal)$p"); done <<< "$omit"
[ "${#args[@]}" -gt 0 ] || { echo "refusing: scripts/release-omitted.list names no path" >&2; exit 1; }
mtime=$(git log -1 --format=%ct "$commit")
git archive --format=tar --prefix=io-qemu/ "$commit" -- . "${args[@]}" | python3 -I -B scripts/repack-archive.py --mtime "$mtime" --out "$out.part"
# verify: no commit id in the first 1 KiB of the tar stream or in any header, every member root:root
tmp_tar=$(mktemp "${TMPDIR:-/tmp}/export-verify.XXXXXX")
trap 'rm -f "$tmp_tar" "$out.part"' EXIT
gzip -dc "$out.part" > "$tmp_tar"
if head -c 1024 "$tmp_tar" | grep -a -q "$commit"; then echo "refusing: the commit id is in the first 1 KiB of the tar stream" >&2; exit 1; fi
if grep -a -q "$commit" "$tmp_tar"; then echo "refusing: the commit id occurs in the archive" >&2; exit 1; fi
if head -c 512 "$tmp_tar" | grep -a -q 'pax_global_header'; then echo "refusing: a pax global header is present" >&2; exit 1; fi
# every member owned by root:root, read from the tar headers with Python's tarfile (the listing of tar -tv differs between tars)
python3 -I -B - "$tmp_tar" <<'PY' || { echo "refusing: a member is not owned by root:root" >&2; exit 1; }
import sys, tarfile
want = (0, 0, 'root', 'root')
n, bad = 0, []
with tarfile.open(sys.argv[1], 'r:') as t:
    for m in t:
        n += 1
        if (m.uid, m.gid, m.uname, m.gname) != want:
            bad.append('%s (uid %d, gid %d, %s:%s)' % (m.name, m.uid, m.gid, m.uname, m.gname))
for b in bad[:10]:
    print('not owned by root:root: ' + b, file=sys.stderr)
if bad or not n:
    print('%d of %d member(s) not owned by root:root' % (len(bad), n), file=sys.stderr)
    sys.exit(1)
print('owner   %d members, every one uid 0, gid 0, root:root' % n)
PY
mv "$out.part" "$out"
sz=$(wc -c < "$out" | tr -d ' ')
echo "commit  $commit"
echo "archive $out"
echo "sha256  $(shasum -a 256 "$out" | cut -d' ' -f1)"
echo "size    $sz bytes   omitted prebuilt blobs: ${#args[@]}   member mtime: $(date -u -r "$mtime" '+%F %T' 2>/dev/null || date -u -d "@$mtime" '+%F %T') UTC"
echo "note    the archive holds source only, no binary. A binary you build from it must go through scripts/finish-binary.sh before you"
echo "        share it (on macOS this is required: the linker keeps your home path in the debug map), then check it with"
echo "        scripts/check-release.sh <this archive> --binary <the finished binary>."
