#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make the --fw-words file for scripts/check-release.py from YOUR OWN firmware images.

usage: make-fw-words.py --out FILE IMAGE [IMAGE ...]

Reads the image files you name (the flash image, the images of the other cores: whatever files your build step wrote) and writes
FILE, which holds only hashes. The file is private to you: do not put it into the tree. It contains no firmware text and no
firmware bytes: for each image it stores
  words    sha256 (first 8 bytes) of every 32-bit little-endian word at a 4-byte aligned offset, except 0, 0xffffffff and values
           below 0x10000 (too common to say anything). Check (g) of check-release.py asks of each hex literal of 6 or more digits
           in our lines whether its value is in this set.
  strings  sha256 (first 8 bytes) of every printable-ASCII run of 8 or more characters, after normalisation (white space collapsed,
           printf conversions and numbers replaced by '#'), and of every 24-character window of such a run of 24 or more
           characters that holds at least 14 letters or digits. Check (g) asks of each string literal and each comment in our
           lines whether its normalised text, or a 24-character window of it, is in this set.
  runs     sha256 (first 8 bytes) of every run of 4 consecutive words of such a string (words split at white space, at least 8
           letters or digits in the run). Check (g) asks of each quoted string in code and in comments whether one of its runs of
           4 words is in this set, so that a short quotation of a firmware log line is found.
  Numbers (decimal and hex, also inside names) are replaced by '#', so "W1161 id 0xe6" and a firmware format "W1161 id 0x%02x" agree.
Nothing is sent anywhere; the images are only read. The tool does not run the images or print any content of them.
"""
import argparse
import hashlib
import json
import re
import struct
import sys
from array import array

K = 24            # window length of the string test
GRAM = 4          # words in a run (a quoted string of ours is compared with the firmware strings by runs of this many words)
MIN_GRAM_ALNUM = 8
MIN_ALNUM = 14    # a window with fewer letters and digits than this (dashes, rulers, punctuation) says nothing and is not stored
MIN_STR = 8       # shortest printable run that counts
MIN_WORD = 0x10000
MAGIC = b'FWWORDS1\n'

_SPEC = re.compile(r'%[-+ #0-9.*]*(?:hh|h|ll|l|z|j|t|L)?[diouxXeEfgGaAcspn%]')
_NUM = re.compile(r'0[xX][0-9a-fA-F]+|[0-9]+(?:\.[0-9]+)?')
_WS = re.compile(r'\s+')
# synthetic strings that make both programs agree on the normalisation (nothing firmware-related)
VECTORS = ['  alpha: value=%d  (%08x) done ', 'Total 12 items, 0x1F00 free\t%s', 'a%%b %5.2f x3 y', 'id 0x%02X and 0xe6']


def norm(s):
    """Normalised text: the same function is in scripts/check-release.py."""
    s = _SPEC.sub('#', s).replace('0x#', '#').replace('0X#', '#')
    s = _NUM.sub('#', s)
    return _WS.sub(' ', s).strip()


def grams(n):
    w = n.split(' ')
    for i in range(len(w) - GRAM + 1):
        g = ' '.join(w[i:i + GRAM])
        if sum(ch.isalnum() for ch in g) >= MIN_GRAM_ALNUM:
            yield g


def h8(b):
    return hashlib.sha256(b).digest()[:8]


def selftest():
    return hashlib.sha256('\n'.join(norm(v) for v in VECTORS).encode()).hexdigest()[:16]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', required=True)
    ap.add_argument('images', nargs='+')
    a = ap.parse_args()
    words, strs, wins, runs = set(), set(), set(), set()
    total = 0
    run = re.compile(rb'[\x20-\x7e\t]{%d,}' % MIN_STR)
    for path in a.images:
        data = open(path, 'rb').read()
        total += len(data)
        data4 = data[:len(data) & ~3]
        arr = array('I')
        arr.frombytes(data4)
        if sys.byteorder == 'big':
            arr.byteswap()
        for v in set(arr):
            if MIN_WORD <= v < 0xffffffff:
                words.add(h8(struct.pack('<I', v)))
        for m in run.finditer(data):
            n = norm(m.group(0).decode('ascii'))
            if len(n) >= MIN_STR:
                strs.add(h8(n.encode()))
                for g in grams(n):
                    runs.add(h8(g.encode()))
                for i in range(len(n) - K + 1):
                    w = n[i:i + K]
                    if sum(ch.isalnum() for ch in w) >= MIN_ALNUM:
                        wins.add(h8(w.encode()))
    meta = {'version': 1, 'K': K, 'min_alnum': MIN_ALNUM, 'min_str': MIN_STR, 'min_word': MIN_WORD, 'images': len(a.images), 'bytes': total,
            'norm_selftest': selftest(), 'words': len(words), 'strings': len(strs), 'windows': len(wins), 'runs': len(runs), 'gram': GRAM, 'min_gram_alnum': MIN_GRAM_ALNUM}
    with open(a.out, 'wb') as f:
        f.write(MAGIC)
        f.write((json.dumps(meta, sort_keys=True) + '\n').encode())
        for tag, items in ((b'W', words), (b'S', strs), (b'K', wins), (b'G', runs)):
            f.write(tag + struct.pack('<I', len(items)))
            f.write(b''.join(sorted(items)))
    print('wrote %s: %d images, %d bytes read; %d words, %d strings, %d windows, %d runs (hashes only)' % (
        a.out, len(a.images), total, len(words), len(strs), len(wins), len(runs)))


if __name__ == '__main__':
    main()
