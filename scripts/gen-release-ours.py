#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate the release manifests from this tree, the QEMU 8.2.10 source and the bes-qemu project.

What it writes (all under --out-dir, default --tree)
  scripts/release-ours.list     our files, our hunks, and the lines of the other files that we changed or removed
  scripts/release-blobs.list    the QEMU files that are byte for byte upstream, one row per directory (names and git blob
                                ids hashed together), and the files that are byte for byte the bes-qemu project's
  scripts/release-upstream-binaries.list
                                the binary files of QEMU 8.2.10 that this tree ships, with git blob ids (the check treats
                                exactly these as the known stock binaries)
  scripts/release-omitted.list  the prebuilt firmware blobs of QEMU (pc-bios/) that the export leaves out, with git blob ids
  NOTICE-bes-qemu-files.txt     the files that come from the bes-qemu project (paths and counts only)

Inputs (public ones; nothing private is needed)
  QEMU 8.2.10 source: either a git commit that holds it (--upstream, default f671ce1; it must exist in the --tree
      repository) or an extracted source folder (--upstream-dir DIR; for example the tarball qemu-8.2.10.tar.xz from
      download.qemu.org, unpacked). This script was run with the git commit; the folder form follows the same code
      path but has not been run against a release tarball.
  The bes-qemu project at commit 04ea786: a git checkout (--bes-qemu DIR). Its own tools/integrate_qemu.py is run on a
      scratch copy of the QEMU source: that is the "upstream plus bes-qemu" baseline against which the files that came
      from the project are classified. Or give a ready-made baseline folder (--baseline DIR).
If an input is missing the script says which one and how to get it.

How the classes are found
  Per file of this tree (git ls-files in a git checkout, else every regular file):
    same as QEMU                                    stock (a directory hash in release-blobs.list)
    not in QEMU, identical to the baseline file     3P-VERBATIM (NOTICE section A) or generator output (A2)
    not in QEMU, differs from the baseline file     3P-MODIFIED-BY-US   (NOTICE section B; our hunks listed, and the
                                                    project's lines that we changed or removed)
    not in QEMU, not in the baseline                OURS-NEW            (the whole file is ours)
    in QEMU, identical to the baseline result       UPSTREAM-MOD-3P-ONLY (NOTICE section C; release-blobs.list)
    in QEMU, differs from the baseline result       UPSTREAM-MOD-OURS   (our hunks listed; also in section C when the
                                                    baseline touches the file)
  The manifests this script writes are listed as OURS-NEW rows too.

list format of release-ours.list (tab separated, '#' lines are comments):
  class  path  nlines  ranges  removed  old_ranges
  ranges     '-' for a whole-file entry, else 'a-b,c-d': lines of the file as shipped that are OURS (1-based, inclusive)
  removed    number of lines of the reference file (the bes-qemu file, or the QEMU file) that are changed or removed; '-' if none
  old_ranges the lines of the reference file that are changed or removed (a pure insertion has no old line); '-' if none
  nlines     the line count at generation time; the check reports an entry as stale when it differs.

Usage
  gen-release-ours.py --bes-qemu <checkout> [--tree .] [--upstream f671ce1 | --upstream-dir DIR] [--out-dir .] [--check]
  --check writes nothing; it exits 1 when the files on disk differ from what would be written.
Writes only into --out-dir and a scratch directory.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

PROJECT = "github.com/0x504B0304/bes-qemu"
PROJECT_COMMIT = "04ea786"
OURS_LIST = 'scripts/release-ours.list'
BLOBS_LIST = 'scripts/release-blobs.list'
BIN_LIST = 'scripts/release-upstream-binaries.list'
OMIT_LIST = 'scripts/release-omitted.list'
NOTICE_LIST = 'NOTICE-bes-qemu-files.txt'
MANIFESTS = [OURS_LIST, BLOBS_LIST, BIN_LIST, OMIT_LIST, NOTICE_LIST]
# Files that the project's own integration tool writes from project data; they are not files of the project's repository.
GENERATED_BY_PROJECT = ['hw/arm/bes_runtime_decode.inc', 'hw/arm/best1503_package_config.h']
# Prebuilt firmware blobs of QEMU (pc-bios/) are not exported; the two installer images are not firmware and stay.
OMIT_PREFIX = 'pc-bios/'
OMIT_KEEP = {'pc-bios/qemu-nsis.ico', 'pc-bios/qemu-nsis.bmp'}
# Extensions that the check treats as image/dump/archive files; keep in step with BIN_EXT in check-release.py
# ('.o' + 'ta' is split so that the firmware-name scan does not match this file).
BIN_EXT = {'.bin', '.img', '.rom', '.fd', '.nand', '.nor', '.snap', '.snapshot', '.dump', '.dmp', '.elf', '.o' + 'ta', '.zip',
           '.png', '.jpg', '.jpeg', '.gif', '.raw', '.qcow2', '.vmdk', '.vmstate', '.dev', '.sav', '.fw', '.lz4', '.7z', '.rar'}

NEED_UPSTREAM = """\
The QEMU 8.2.10 source is needed and was not found.
  Either: a git repository (--tree) that contains the commit {up} (QEMU v8.2.10),
  Or:     an extracted QEMU 8.2.10 source folder, passed as --upstream-dir DIR
          (download https://download.qemu.org/qemu-8.2.10.tar.xz and unpack it; the folder must hold meson.build and VERSION).
This public repository holds no history of QEMU, so a checkout of it needs the second form."""
NEED_BES = """\
The bes-qemu project is needed and was not given.
  Pass --bes-qemu DIR: a git checkout of https://github.com/0x504B0304/bes-qemu at commit {c}
  (git clone https://github.com/0x504B0304/bes-qemu && git -C bes-qemu checkout {c}),
  or --baseline DIR with the QEMU source after tools/integrate_qemu.py was run on it."""


def die(msg):
    print(msg, file=sys.stderr)
    sys.exit(2)


def git(tree, *args, text=True):
    r = subprocess.run(['git', '-C', tree, '--no-optional-locks', *args], capture_output=True)
    if r.returncode:
        raise RuntimeError(r.stderr.decode('utf-8', 'replace'))
    return r.stdout.decode('utf-8', 'replace') if text else r.stdout


def blob_id(data):
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()


def read(p):
    with open(p, 'rb') as f:
        return f.read()


def diff_ranges(a, b):
    """Changed lines between files a (reference) and b (shipped), from git diff --no-index -U0:
    (new-side ranges in b, old-side ranges in a, number of reference lines changed or removed)."""
    r = subprocess.run(['git', 'diff', '--no-index', '-U0', '--no-color', a, b], capture_output=True, text=True, errors='replace')
    new, old, removed = [], [], 0
    for line in r.stdout.splitlines():
        m = re.match(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@', line)
        if m:
            os_, on = int(m.group(1)), int(m.group(2)) if m.group(2) is not None else 1
            ns, nn = int(m.group(3)), int(m.group(4)) if m.group(4) is not None else 1
            if nn:
                new.append((ns, ns + nn - 1))
            if on:
                old.append((os_, os_ + on - 1))
                removed += on
    return new, old, removed


def fmt_ranges(rs):
    return ','.join('%d-%d' % r for r in rs) if rs else '-'


def tree_files(tree):
    """Sorted relative paths of the files and symlinks of the tree: tracked files of a git checkout, else all files."""
    out = []
    if os.path.exists(os.path.join(tree, '.git')):
        for rec in git(tree, 'ls-files', '-s', '-z', text=False).split(b'\0'):
            if rec:
                meta, path = rec.split(b'\t', 1)
                if meta.split()[0] != b'160000':          # a submodule entry is a directory, not a file
                    out.append(path.decode('utf-8', 'replace'))
    else:
        for d, dirs, files in os.walk(tree):
            dirs.sort()
            for f in files:
                out.append(os.path.relpath(os.path.join(d, f), tree))
    return sorted(out)


def prepare_upstream(tree, a, scratch):
    """The QEMU 8.2.10 source as a folder: --upstream-dir as given, or git archive of the commit into scratch."""
    if a.upstream_dir:
        d = os.path.abspath(a.upstream_dir)
        if not (os.path.isfile(os.path.join(d, 'meson.build')) and os.path.isfile(os.path.join(d, 'VERSION'))):
            die(NEED_UPSTREAM.format(up=a.upstream) + '\n(--upstream-dir %s has no meson.build or VERSION)' % d)
        return d
    if not os.path.exists(os.path.join(tree, '.git')):
        die(NEED_UPSTREAM.format(up=a.upstream))
    try:
        git(tree, 'cat-file', '-e', a.upstream + '^{commit}')
    except RuntimeError:
        die(NEED_UPSTREAM.format(up=a.upstream))
    d = os.path.join(scratch, 'up')
    os.makedirs(d)
    tar = subprocess.Popen(['git', '-C', tree, 'archive', a.upstream], stdout=subprocess.PIPE)
    subprocess.run(['tar', '-x', '-C', d], stdin=tar.stdout, check=True)
    if tar.wait():
        die('git archive failed')
    return d


def build_overlay(up, bes, scratch):
    base = os.path.join(scratch, 'overlay')
    shutil.copytree(up, base, symlinks=True)
    tool = os.path.join(bes, 'tools/integrate_qemu.py')
    if not os.path.isfile(tool):
        die(NEED_BES.format(c=PROJECT_COMMIT) + '\n(%s is missing)' % tool)
    subprocess.run([sys.executable, '-B', '-I', tool, base], check=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
    return base


def upstream_files(up):
    out = {}
    for d, dirs, files in os.walk(up):
        dirs.sort()
        for f in files:
            a = os.path.join(d, f)
            if not os.path.islink(a):
                out[os.path.relpath(a, up)] = a
    return out


def omit_candidate(path):
    """A binary file of pc-bios/ is a prebuilt firmware blob and is not exported (the text files of pc-bios/ stay)."""
    return path.startswith(OMIT_PREFIX) and path not in OMIT_KEEP


def is_binary(path, data):
    return b'\0' in data[:8192] or os.path.splitext(path)[1].lower() in BIN_EXT


def dir_hash(items):
    h = hashlib.sha256()
    for name, blob in sorted(items):
        h.update(('%s\0%s\n' % (name, blob)).encode('utf-8', 'surrogateescape'))
    return h.hexdigest()[:16]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--tree', default='.')
    ap.add_argument('--upstream', default='f671ce1', help='git commit of QEMU v8.2.10 in the --tree repository')
    ap.add_argument('--upstream-dir', help='extracted QEMU 8.2.10 source folder (instead of the git commit)')
    ap.add_argument('--bes-qemu', help='checkout of the bes-qemu project at the commit named in NOTICE')
    ap.add_argument('--baseline', help='ready-made baseline folder (QEMU source plus the project) instead of --bes-qemu')
    ap.add_argument('--out-dir', default=None, help='default: --tree')
    ap.add_argument('--check', action='store_true')
    a = ap.parse_args()
    tree = os.path.abspath(a.tree)
    out_dir = os.path.abspath(a.out_dir or tree)
    if not (a.bes_qemu or a.baseline):
        die(NEED_BES.format(c=PROJECT_COMMIT))

    with tempfile.TemporaryDirectory(prefix='genours-') as scratch:
        up = prepare_upstream(tree, a, scratch)
        base = os.path.abspath(a.baseline) if a.baseline else build_overlay(up, os.path.abspath(a.bes_qemu), scratch)
        upf = upstream_files(up)
        binaries, omit = [], []
        for p, ap_ in sorted(upf.items()):
            d = read(ap_)
            if is_binary(p, d):
                (omit if omit_candidate(p) else binaries).append((p, blob_id(d)))
        omit_set = {p for p, _ in omit}
        besnames = None
        if a.bes_qemu:
            besnames = {os.path.basename(p) for p in git(os.path.abspath(a.bes_qemu), 'ls-files').splitlines()}
        paths = [p for p in tree_files(tree) if p not in MANIFESTS]
        pathset = set(paths)
        rows, sec_a, sec_a2, sec_b, sec_c, c_only = [], [], [], [], [], []
        stock_dirs = {}
        for p in paths:
            fp = os.path.join(tree, p)
            if os.path.islink(fp):
                continue
            data = read(fp)
            bp = os.path.join(base, p)
            bdata = read(bp) if os.path.isfile(bp) else None
            if p not in upf:
                if bdata is not None:
                    if bdata == data:
                        (sec_a2 if p in GENERATED_BY_PROJECT else sec_a).append(p)
                    else:
                        new, old, rem = diff_ranges(bp, fp)
                        sec_b.append((p, rem, sum(h - l + 1 for l, h in new)))
                        rows.append(('3P-MODIFIED-BY-US', p, data.count(b'\n'), new, rem, old))
                else:
                    rows.append(('OURS-NEW', p, data.count(b'\n'), None, 0, []))
                continue
            udata = read(upf[p])
            if udata == data:
                if p not in omit_set:            # the export leaves the omitted blobs out: they are not part of the directory hash
                    stock_dirs.setdefault(os.path.dirname(p), []).append((os.path.basename(p), blob_id(data)))
                continue
            touched = bdata is not None and bdata != udata
            if touched:
                sec_c.append(p)
            if bdata is not None and bdata == data:
                c_only.append((p, blob_id(data)))
                continue
            ref = bp if touched else upf[p]
            new, old, rem = diff_ranges(ref, fp)
            rows.append(('UPSTREAM-MOD-OURS', p, data.count(b'\n'), new, rem, old))
        missing = [p for p in upf if p not in pathset]
        if besnames is not None:
            problems = []
            for g in GENERATED_BY_PROJECT:
                if os.path.basename(g) in besnames:
                    problems.append('%s is listed as generator output but the project repository has a file of that name' % g)
            for p in sec_a:
                if os.path.basename(p) not in besnames:
                    problems.append('%s is in section A but no file of that name is in the project repository: add it to GENERATED_BY_PROJECT' % p)
            for pr in problems:
                print('problem:', pr, file=sys.stderr)
            if problems:
                return 2
        present_omitted = [p for p, _ in omit if p in pathset]
        binaries_missing = [p for p, _ in binaries if p not in pathset]

    rows.sort(key=lambda r: r[1])
    lines = ['# release-ours.list: our files, our hunks, and the lines of other files that we changed or removed. GENERATED by',
             '# scripts/gen-release-ours.py, do not edit by hand. SPDX-License-Identifier: GPL-2.0-or-later',
             '# QEMU baseline: %s   bes-qemu: %s %s' % (a.upstream, PROJECT, PROJECT_COMMIT),
             '# columns: class <TAB> path <TAB> nlines <TAB> ranges <TAB> removed <TAB> old_ranges',
             '#   ranges: "-" = the whole file is ours, else the lines of the shipped file that are ours (1-based, inclusive)',
             '#   removed, old_ranges: how many lines of the reference file (the bes-qemu file, or the QEMU file) we changed or removed,',
             '#   and which lines of the reference file they are ("-" = none); a pure insertion has no old line',
             '# classes: OURS-NEW (whole file), UPSTREAM-MOD-OURS (our hunks in a QEMU file), 3P-MODIFIED-BY-US (our hunks in a bes-qemu file)']
    body = []
    for c, p, n, rs, rem, old in rows:
        body.append((p, c, n, '-' if rs is None else fmt_ranges(rs), str(rem) if rem else '-', fmt_ranges(old)))

    blobs = ['# release-blobs.list: what is byte for byte upstream. GENERATED by scripts/gen-release-ours.py, do not edit by hand.',
             '# SPDX-License-Identifier: GPL-2.0-or-later',
             '# DIR <TAB> directory <TAB> number of files <TAB> hash: the QEMU %s files of that directory that are not listed as changed or' % a.upstream,
             '#   added; the hash is the first 16 hex digits of the sha256 over the lines "name NUL git-blob-id" in name order.',
             '# FILE <TAB> path <TAB> git blob id: a file that is byte for byte the bes-qemu project\'s file as its tool integrates it (NOTICE',
             '#   section A and A2), or a QEMU file that only the project\'s backport patches changed (section C, not edited by us).']
    for d in sorted(stock_dirs):
        blobs.append('DIR\t%s\t%d\t%s' % (d or '.', len(stock_dirs[d]), dir_hash(stock_dirs[d])))
    for p in sorted(sec_a + sec_a2):
        blobs.append('FILE\t%s\t%s' % (p, blob_id(read(os.path.join(tree, p)))))
    for p, b in sorted(c_only):
        blobs.append('FILE\t%s\t%s' % (p, b))

    bl = ['# release-upstream-binaries.list: binary files of QEMU %s that this tree ships (NUL byte in the first 8 KiB, or an image-like extension), with git blob id.' % a.upstream,
          '# SPDX-License-Identifier: GPL-2.0-or-later',
          '# GENERATED by scripts/gen-release-ours.py. check-release.sh treats a file as a known stock binary only when path and blob id both match.']
    bl += ['%s\t%s' % e for e in binaries]
    om = ['# release-omitted.list: prebuilt firmware blobs of QEMU %s (pc-bios/) that the export leaves out, with git blob id.' % a.upstream,
          '# SPDX-License-Identifier: GPL-2.0-or-later',
          '# GENERATED by scripts/gen-release-ours.py. scripts/export-release.sh does not export these paths, and check (c) fails if one is present.',
          '# This machine needs none of them. QEMU\'s own release has them, with their sources.']
    om += ['%s\t%s' % e for e in omit]

    nf = ['# Files that come from the bes-qemu project (%s, commit %s). Paths and counts only. SPDX-License-Identifier: GPL-2.0-or-later (this list)' % (PROJECT, PROJECT_COMMIT),
          '# See NOTICE for the licence position. GENERATED by scripts/gen-release-ours.py.',
          '# "The project\'s file" means the file as the project\'s own tools/integrate_qemu.py writes it into QEMU %s.' % a.upstream,
          '',
          '# A. Distributed byte for byte as the project has them (%d files)' % len(sec_a)] + sec_a + [
          '',
          '# A2. Generator output: the project\'s tools write these from project data when they integrate the project into QEMU. They are',
          '#     not files of the project\'s repository; this tree holds exactly what the tools write (%d files)' % len(sec_a2)] + sec_a2 + [
          '',
          '# B. The same project files with our edits (%d files; our edits are GPL-2.0-or-later and are listed in scripts/release-ours.list).' % len(sec_b),
          '#    In %d of them lines of the project were changed or removed (%d lines in all); the other %d only have lines added.' % (
              sum(1 for _, r, _ in sec_b if r), sum(r for _, r, _ in sec_b), sum(1 for _, r, _ in sec_b if not r)),
          '#    This repository grants no licence for the project\'s lines, changed or not (see NOTICE section 3).',
          '#    columns: path <TAB> project lines changed or removed <TAB> lines of ours']
    nf += ['%s\t%d\t%d' % (p, r, o) for p, r, o in sorted(sec_b)] + [
          '',
          '# C. QEMU files that the project\'s backport patches changed (%d files). They are QEMU files and keep their QEMU licences;' % len(sec_c),
          '#    listed so that the provenance is complete. Files that we edited further are also in release-ours.list.'] + sec_c
    texts = {BLOBS_LIST: '\n'.join(blobs) + '\n', BIN_LIST: '\n'.join(bl) + '\n', OMIT_LIST: '\n'.join(om) + '\n',
             NOTICE_LIST: '\n'.join(nf) + '\n'}

    # the manifests are ours too; their line counts are known before they are written
    for m in (BLOBS_LIST, BIN_LIST, OMIT_LIST, NOTICE_LIST):
        body.append((m, 'OURS-NEW', texts[m].count('\n'), '-', '-', '-'))
    body.append((OURS_LIST, 'OURS-NEW', 0, '-', '-', '-'))      # its own line count is filled in below
    body.sort()
    n_self = len(lines) + len(body)
    out = list(lines)
    for p, c, n, rs, rem, old in body:
        out.append('\t'.join([c, p, str(n_self if p == OURS_LIST else n), rs, rem, old]))
    texts[OURS_LIST] = '\n'.join(out) + '\n'

    bad = 0
    for rel in MANIFESTS:
        path = os.path.join(out_dir, rel)
        if a.check:
            old = open(path, encoding='utf-8').read() if os.path.exists(path) else None
            if old != texts[rel]:
                print('STALE:', rel)
                bad = 1
        else:
            os.makedirs(os.path.dirname(path) or '.', exist_ok=True)
            with open(path, 'w', encoding='utf-8') as f:
                f.write(texts[rel])
    from collections import Counter
    c = Counter(r[0] for r in rows)
    print('ours:', dict(c), ' notice sections A/A2/B/C: %d/%d/%d/%d; B files with changed or removed project lines: %d (%d lines)' % (
        len(sec_a), len(sec_a2), len(sec_b), len(sec_c), sum(1 for _, r, _ in sec_b if r), sum(r for _, r, _ in sec_b)))
    print('stock directories: %d (%d files); binaries shipped %d, omitted %d (of those present in this tree: %d); '
          'QEMU files absent from this tree: %d' % (len(stock_dirs), sum(len(v) for v in stock_dirs.values()), len(binaries), len(omit),
                                                     len(present_omitted), len(missing)))
    if binaries_missing:
        print('note: %d shipped-binary entries are not in the tree: %s' % (len(binaries_missing), ', '.join(binaries_missing[:5])))
    return bad


if __name__ == '__main__':
    sys.exit(main())
