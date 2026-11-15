#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Re-pack the tar stream of `git archive` into a deterministic .tar.gz.

usage: git archive --format=tar --prefix=io-qemu/ <commit> ... | repack-archive.py --mtime SECONDS --out FILE.tar.gz

What it changes against the git archive output: the pax global header (it carries the commit id of the repository the archive
was made from) is dropped; every member is owned by root:root (uid 0, gid 0, names "root"); every member has the same mtime
(the commit date, given by --mtime); the modes are 0755 (directories, executables), 0644 (other files) and 0777 (symlinks);
the gzip header has no file name and no time. The member order and the contents are those of git archive. Writes FILE.tar.gz
only (through FILE.tar.gz.part); nothing else.
"""
import argparse
import gzip
import os
import sys
import tarfile


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--mtime', type=int, required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    part = a.out + '.part'
    n = 0
    with open(part, 'wb') as raw:
        gz = gzip.GzipFile(filename='', mode='wb', fileobj=raw, mtime=0, compresslevel=9)
        with tarfile.open(fileobj=sys.stdin.buffer, mode='r|') as src, \
                tarfile.open(fileobj=gz, mode='w|', format=tarfile.PAX_FORMAT) as dst:
            for ti in src:
                keep = ti.isdir() or ti.isfile() or ti.issym()
                if not keep:
                    sys.exit('unexpected member type in the archive: %r' % ti.name)
                ti.pax_headers = {}
                ti.uid = ti.gid = 0
                ti.uname = ti.gname = 'root'
                ti.mtime = a.mtime
                ti.mode = 0o777 if ti.issym() else (0o755 if (ti.isdir() or ti.mode & 0o111) else 0o644)
                if ti.isfile():
                    dst.addfile(ti, src.extractfile(ti))
                else:
                    dst.addfile(ti)
                n += 1
        gz.close()
    os.replace(part, a.out)
    print('repacked %d members into %s' % (n, a.out), file=sys.stderr)


if __name__ == '__main__':
    main()
