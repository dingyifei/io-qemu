#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Release checks on an exported tree. Called by scripts/check-release.sh (which unpacks an archive first); can be run
directly on a directory: python3 -I scripts/check-release.py <dir> [options]. Read-only on the tree.

Checks (each prints PASS / FAIL / INFO / SKIP and counts):
  (a) excluded-source names, in file names and contents (text and binary), case-insensitive; a short allowlist
      names the one known upstream QEMU phrase that contains one of them
  (b) no home path of the person who built it, and not their user name, in any file or symlink target
  (c) no firmware or NAND images, snapshots, dumps or frames, and no unexplained binary: by extension, by magic number,
      by content (a NUL byte, or content that is not valid UTF-8 text), by size (a file over 1 MiB that is not a known
      stock file), and text-encoded dumps (very long hex or base64 lines, long runs of hex lines); the stock upstream binaries
      are known by path AND git blob id from scripts/release-upstream-binaries.list; the prebuilt firmware blobs that the
      export leaves out (scripts/release-omitted.list) must not be present
      the documentation screenshots are known by path AND sha256 from scripts/release-images.list and must carry no text chunks
      (tEXt, zTXt, iTXt, eXIf, tIME); any other picture file fails
  (d) every file listed as ours as a WHOLE file (class OURS-NEW) that is source-like (source, scripts, documents, lists)
      has the SPDX line GPL-2.0-or-later
  (e) no .git, build/, .cache
  (f) NOTICE, README.md, COPYING and the manifests are present
  (g) the firmware-derived scan over OUR lines (whole files and hunks from scripts/release-ours.list). The hits are
      decided against the table of expected KEEP hits, scripts/keep-hits.tsv (made by scripts/gen-keep-table.py: path, kind
      of hit, count; no hit text). (g) FAILS on a hit in a file or of a kind that the table does not list, and on a count
      above the listed one. Kinds: addresses in firmware windows, firmware and product names, release and symbol names in
      comments, string-match calls, byte tables, and, with --fw-words, every hex literal of 6 or more digits (also with a
      u/U/l/L suffix, also in comments) whose value is a 32-bit word of the user's images, and every string literal and
      comment text that occurs in the printable strings of the user's images. The KEEP hits are printed as information, and
      so is the heading OWNER-PUBLISHED: register-level models, board wiring, the BLE controller exchange-memory model, GPU/format
      tables and the chip models that are listed in the same table; the owner decided on 2026-11-15 and, for the chip models, on
      2026-11-26 that they are published (they are counted, not scrubbed).
  (h) optional: --binary FILE, the built emulator binary: home paths, user name, excluded names, AND that the binary is a
      FINISHED one (scripts/finish-binary.sh: debug map stripped, ad-hoc signed). An unfinished binary fails (h).
  (i) every file is accounted for by a manifest: a file is byte for byte QEMU (a directory hash in scripts/release-blobs.list),
      or the project's file (a blob id there), or listed in NOTICE-bes-qemu-files.txt, or listed in scripts/release-ours.list.
      A file in no manifest, an edited stock file and a missing stock file fail.

Options: --prov-scan FILE  the provenance scan script that holds the firmware-name regexes (they are read from it with
                           ast, never copied into this tree, so that the release does not carry them);
         --fw-words FILE   made by scripts/make-fw-words.py from your own images: hashes of their 32-bit words and printable
                           strings (no firmware text); needed for the hex-literal, string-literal and comment tests;
         --fw-strings FILE printable strings of the user's own firmware (plain text); optional extra for the string tests;
         --allow-skip      the scans that need --prov-scan or --fw-words may be skipped (the run prints INCOMPLETE and exits 0
                           when nothing failed); without it a run that skipped them exits with status 2;
         --user NAME       extra user names to look for (the current user name and home directory are always used);
         --binary FILE     (h); --emit-hits FILE  write every (g) hit as path, kind, count (for scripts/gen-keep-table.py);
         -v                list every hit, not the first 25 per check.
Exit status: 0 all checks passed and none was skipped (or --allow-skip), 1 a check failed, 2 INCOMPLETE (a scan was skipped and
--allow-skip is not given), 64 usage error.
"""
import argparse
import ast
import collections
import getpass
import hashlib
import json
import os
import re
import struct
import subprocess
import sys

# The excluded names are written in pieces so that this file does not contain them itself.
EXCL_NAMES = [b'rw' + b'bt', b'yo' + b'da', b'atc' + b'1441', b'reg_lcdc' + b'\\.h', b'disp_hw' + b'quad', b'AiBT' + b'SOcDSP']
EXCL_RE = re.compile(b'|'.join(EXCL_NAMES), re.I)
# (phrase regex, path) pairs that are allowed to match; the phrase is removed before matching.
ALLOW = [(re.compile(b'Yo' + b'da conditions', re.I), 'docs/devel/style.rst')]
USERS = b'/Use' + b'rs/'

# ('.o' + 'ta' is split so that the firmware-name scan of (g) does not match this file.)
# scripts/gen-release-ours.py has the same set (BIN_EXT): it lists the stock upstream files with these extensions.
BIN_EXT = {'.bin', '.img', '.rom', '.fd', '.nand', '.nor', '.snap', '.snapshot', '.dump', '.dmp', '.elf', '.o' + 'ta', '.zip',
           '.png', '.jpg', '.jpeg', '.gif', '.raw', '.qcow2', '.vmdk', '.vmstate', '.dev', '.sav', '.fw', '.lz4', '.7z', '.rar'}
MAGICS = [(b'\x7fELF', 'ELF'), (b'\x89PNG', 'PNG'), (b'\xff\xd8\xff', 'JPEG'), (b'QFI\xfb', 'qcow2'), (b'QEVM', 'QEMU vmstate'),
          (b'PK\x03\x04', 'zip'), (b'\x1f\x8b', 'gzip'), (b'BZh', 'bzip2'), (b'\xfd7zXZ', 'xz'), (b'ANDROID!', 'android boot'),
          (b'GIF8', 'GIF'), (b'Rar!', 'rar'), (b'7z\xbc\xaf', '7z')]
BIG = 1024 * 1024
SPDX_OK = b'SPDX-License-Identifier: GPL-2.0-or-later'
SRC_EXT = {'.c', '.h', '.inc', '.py', '.sh', '.js', '.html', '.css', '.S', '.y', '.l', '.cc', '.cpp', '.md', '.txt', '.list', '.tsv'}
SRC_NAMES = {'meson.build', 'Makefile', 'NOTICE'}

# manifests (written by scripts/gen-release-ours.py)
OURS_LIST = 'scripts/release-ours.list'
BLOBS_LIST = 'scripts/release-blobs.list'
BIN_LIST = 'scripts/release-upstream-binaries.list'
OMIT_LIST = 'scripts/release-omitted.list'
NOTICE_LIST = 'NOTICE-bes-qemu-files.txt'
KEEP_TABLE = 'scripts/keep-hits.tsv'
IMG_LIST = 'scripts/release-images.list'
PNG_META = {b'tEXt', b'zTXt', b'iTXt', b'eXIf', b'tIME'}

# Hex literals: 8 digits with a firmware-window top; all hex literals of 6 or more digits (suffix allowed) for --fw-words.
HEX8 = re.compile(r'\b0[xX]([0-9a-fA-F]{8})(?![0-9a-fA-F])')
HEX6 = re.compile(r'\b0[xX]([0-9a-fA-F]{6,})(?:[uU]?[lL]{0,2}|[lL]{1,2}[uU]?)(?![0-9a-zA-Z_])')
RE_FIXED = {
    'strmatch': re.compile(r'(strstr|strncmp|strcmp|strcasestr|memcmp|g_str_has_prefix|g_str_has_suffix|g_strrstr)\s*\([^;]*"[^"]{6,}"'),
    'bytetab': re.compile(r'^\s*((0[xX][0-9a-fA-F]{1,8}|[0-9]{1,3})[uUlL]*\s*,\s*){6,}'),
}
STR = re.compile(r'"((?:[^"\\\n]|\\.)*)"')
FMT = re.compile(r'%[-+ #0-9.*lhzjt]*[a-zA-Z]|\\[nrt0]|\\x[0-9a-fA-F]{2}|\\.')

# the normalisation of scripts/make-fw-words.py (a self-test value in the words file proves that both agree)
FW_K = 24          # window length of the string test; the words file records the one it was made with
FW_MIN_ALNUM = 14
FW_GRAM = 4
FW_MIN_GRAM_ALNUM = 8
_SPEC = re.compile(r'%[-+ #0-9.*]*(?:hh|h|ll|l|z|j|t|L)?[diouxXeEfgGaAcspn%]')
_NUM = re.compile(r'0[xX][0-9a-fA-F]+|[0-9]+(?:\.[0-9]+)?')
_WS = re.compile(r'\s+')
VECTORS = ['  alpha: value=%d  (%08x) done ', 'Total 12 items, 0x1F00 free\t%s', 'a%%b %5.2f x3 y', 'id 0x%02X and 0xe6']


def fw_norm(s):
    s = _SPEC.sub('#', s).replace('0x#', '#').replace('0X#', '#')
    s = _NUM.sub('#', s)
    return _WS.sub(' ', s).strip()


def h8(b):
    return hashlib.sha256(b).digest()[:8]


class Sorted8:
    """A sorted array of 8-byte hashes in one bytes object, searched by bisection."""
    def __init__(self, data):
        self.mv = memoryview(data)
        self.n = len(data) // 8

    def __contains__(self, key):
        lo, hi = 0, self.n
        while lo < hi:
            mid = (lo + hi) // 2
            if self.mv[mid * 8:mid * 8 + 8].tobytes() < key:
                lo = mid + 1
            else:
                hi = mid
        return lo < self.n and self.mv[lo * 8:lo * 8 + 8].tobytes() == key


class FwWords:
    def __init__(self, path):
        data = open(path, 'rb').read()
        if not data.startswith(b'FWWORDS1\n'):
            raise ValueError('not a words file made by scripts/make-fw-words.py')
        i = data.index(b'\n', 9)
        self.meta = json.loads(data[9:i])
        want = hashlib.sha256('\n'.join(fw_norm(v) for v in VECTORS).encode()).hexdigest()[:16]
        if self.meta.get('norm_selftest') != want:
            raise ValueError('the words file was made with another normalisation than this checker: make it again')
        if (self.meta.get('K'), self.meta.get('min_alnum'), self.meta.get('gram'), self.meta.get('min_gram_alnum')) != \
                (FW_K, FW_MIN_ALNUM, FW_GRAM, FW_MIN_GRAM_ALNUM):
            raise ValueError('the words file has another window length or letter rule than this checker: make it again')
        i += 1
        self.sets = {}
        for tag in (b'W', b'S', b'K', b'G'):
            if data[i:i + 1] != tag:
                raise ValueError('the words file is damaged')
            n = struct.unpack('<I', data[i + 1:i + 5])[0]
            self.sets[tag] = Sorted8(data[i + 5:i + 5 + 8 * n])
            i += 5 + 8 * n
        self.min_word = self.meta.get('min_word', 0x10000)

    def word(self, v):
        return self.min_word <= v < 0xffffffff and h8(struct.pack('<I', v)) in self.sets[b'W']

    def quote(self, s):
        """True when a quoted string matches as a whole, or by a run of 4 words, or by a 24-character window."""
        if self.text(s):
            return True
        n = fw_norm(s)
        w = n.split(' ')
        for i in range(len(w) - FW_GRAM + 1):
            g = ' '.join(w[i:i + FW_GRAM])
            if sum(ch.isalnum() for ch in g) >= FW_MIN_GRAM_ALNUM and h8(g.encode()) in self.sets[b'G']:
                return True
        return False

    def text(self, s, whole=True):
        """True when the normalised text, or one of its 24-character windows, occurs in the printable strings of the images."""
        n = fw_norm(s)
        if whole and len(n) >= 8 and h8(n.encode()) in self.sets[b'S']:
            return True
        for i in range(len(n) - FW_K + 1):
            w = n[i:i + FW_K]
            if sum(ch.isalnum() for ch in w) >= FW_MIN_ALNUM and h8(w.encode()) in self.sets[b'K']:
                return True
        return False


class Report:
    def __init__(self, verbose):
        self.verbose = verbose
        self.failed = 0
        self.skipped = []

    def line(self, tag, text):
        print('[%s] %s' % (tag, text))

    def skip(self, why, text):
        self.skipped.append(why)
        self.line('SKIP', text)

    def result(self, code, title, hits, detail=None, ok_text='0 hits'):
        """hits: number; detail: list of strings."""
        if hits:
            self.failed += 1
            self.line('FAIL', '(%s) %s: %s' % (code, title, hits if isinstance(hits, str) else '%d hit(s)' % hits))
            lim = len(detail or []) if self.verbose else 25
            for d in (detail or [])[:lim]:
                print('         ' + d)
            if detail and len(detail) > lim:
                print('         ... %d more (use -v)' % (len(detail) - lim))
        else:
            self.line('PASS', '(%s) %s: %s' % (code, title, ok_text))


def walk(root):
    """(relative path, absolute path) of every file and symlink, sorted; directories are not listed."""
    out = []
    for d, dirs, files in os.walk(root):
        dirs.sort()
        for f in sorted(files):
            a = os.path.join(d, f)
            out.append((os.path.relpath(a, root), a))
    return out


def blob_id(data):
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()


def dir_hash(items):
    h = hashlib.sha256()
    for name, blob in sorted(items):
        h.update(('%s\0%s\n' % (name, blob)).encode('utf-8', 'surrogateescape'))
    return h.hexdigest()[:16]


def png_meta_chunks(data):
    """Names of the metadata chunks of a PNG (empty when it has none); None when it is not a well-formed PNG."""
    if not data.startswith(b'\x89PNG\r\n\x1a\n'):
        return None
    pos, found, end = 8, [], False
    while pos + 12 <= len(data):
        n = struct.unpack('>I', data[pos:pos + 4])[0]
        t = data[pos + 4:pos + 8]
        if t in PNG_META:
            found.append(t.decode('ascii'))
        pos += 12 + n
        if t == b'IEND':
            end = True
            break
    return found if end and pos == len(data) else None


def read_list(path):
    rows = []
    if os.path.exists(path):
        for l in open(path, encoding='utf-8', errors='replace'):
            if l.strip() and not l.startswith('#'):
                rows.append(l.rstrip('\n').split('\t'))
    return rows


def read_notice_list(path):
    """{path: section} from NOTICE-bes-qemu-files.txt (sections A, A2, B, C)."""
    out, sec = {}, None
    if os.path.exists(path):
        for l in open(path, encoding='utf-8', errors='replace'):
            m = re.match(r'# (A2|A|B|C)\.', l)
            if m:
                sec = m.group(1)
                continue
            if l.strip() and not l.startswith('#') and sec:
                out[l.split('\t')[0].strip()] = sec
    return out


def load_name_regexes(prov_scan):
    """fwnames and fwcomment regexes from the provenance scan script, read with ast (nothing is executed)."""
    tree = ast.parse(open(prov_scan, encoding='utf-8').read())
    flag = {'I': re.I, 'M': re.M, 'S': re.S}
    out = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == 'RE' for t in node.targets) and isinstance(node.value, ast.Dict):
            for k, v in zip(node.value.keys, node.value.values):
                if isinstance(k, ast.Constant) and isinstance(v, ast.Call) and v.args:
                    fl = 0
                    for x in v.args[1:]:
                        if isinstance(x, ast.Attribute) and x.attr in flag:
                            fl |= flag[x.attr]
                    out[k.value] = re.compile(ast.literal_eval(v.args[0]), fl)
    return out


def comment_text(line):
    s = line.strip()
    if s.startswith(('//', '/*', '*', '#')):
        return s
    i, j = line.find('//'), line.find('/*')
    k = min([x for x in (i, j) if x >= 0], default=-1)
    return line[k:] if k >= 0 else ''


COMMENT_MARK = re.compile(r'^\s*(?:/\*+|//+|\*+/?|#+|<!--)\s*|\s*(?:\*/|-->)\s*$')


def strip_comment(ct):
    return COMMENT_MARK.sub('', ct).strip()


class Hits:
    """Counts (g) hits per kind, and the number of hex literals of 6 or more digits."""
    def __init__(self):
        self.c = collections.Counter()
        self.hex6 = 0


def scan_lines(lines, names, fwtxt, fw, hits):
    c = hits.c
    for l in lines:
        for m in HEX8.finditer(l):
            v = int(m.group(1), 16)
            low = v & 0xfff
            top = v >> 28
            if top == 1:
                if low:
                    c['fw-window address'] += 1
            elif v >> 24 in (0x20, 0x21, 0x22, 0x23):
                if low:
                    c['sram-window address'] += 1
            elif v >> 24 == 0x68:
                if low:
                    c['btram-window address'] += 1
        for m in HEX6.finditer(l):
            hits.hex6 += 1
            if fw is not None and fw.word(int(m.group(1), 16)):
                c['hex literals found in the firmware words'] += 1
        if 'fwnames' in names and names['fwnames'].search(l):
            c['firmware/product names'] += 1
        if RE_FIXED['strmatch'].search(l):
            c['string-match calls'] += 1
        if RE_FIXED['bytetab'].match(l):
            c['byte-table lines'] += 1
        ct = comment_text(l)
        if ct and 'fwcomment' in names and names['fwcomment'].search(ct):
            c['comments naming releases/symbols'] += 1
        if ct and fw is not None:
            t = strip_comment(ct)
            hit = len(t) >= FW_K and fw.text(t, whole=False)
            if not hit:
                # a quoted piece of a comment ("a log line the device printed") is compared as a whole string, too
                for q in STR.finditer(ct):
                    body = q.group(1)
                    if len(body) >= 8 and re.search(r'[A-Za-z]{3}', body) and fw.quote(body):
                        hit = True
                        break
            if hit:
                c['comment text found in the firmware strings'] += 1
        # string literals in code (a literal inside a comment is covered by the comment test)
        if '"' in l and not l.lstrip().startswith(('//', '*', '/*', '#include')):
            code = l[:len(l) - len(ct)] if ct else l
            for m in STR.finditer(code):
                body = m.group(1)
                seg = max(FMT.split(body), key=len).strip()
                found = bool(fwtxt and len(seg) >= 10 and re.search(r'[A-Za-z]{3}', seg) and seg in fwtxt)
                if not found and fw is not None and len(body) >= 8 and re.search(r'[A-Za-z]{3}', body) and fw.quote(body):
                    found = True
                if found:
                    c['literals found in the firmware'] += 1


def load_keep_table(path):
    """scripts/keep-hits.tsv -> (keep {(path, kind): count}, open [(path, symbol, lines, kind)]); None when the file is missing."""
    if not os.path.exists(path):
        return None
    keep, opn, sec = {}, [], None
    for l in open(path, encoding='utf-8'):
        l = l.rstrip('\n')
        if l.startswith('['):
            sec = l.strip()
            continue
        if not l.strip() or l.startswith('#'):
            continue
        f = l.split('\t')
        if sec == '[KEEP]' and len(f) >= 3:
            keep[(f[0], f[1])] = int(f[2])
        elif sec == '[OWNER-PUBLISHED]' and len(f) >= 4:
            opn.append((f[0], f[1], int(f[2]), f[3]))
    return keep, opn


def macho_unfinished(path):
    """None when the file is not a Mach-O file; else the number of debug-map (STAB) symbol entries in it (0 after strip -S)."""
    data = open(path, 'rb').read()
    slices = []
    magic = data[:4]
    if magic == b'\xca\xfe\xba\xbe':
        n = struct.unpack('>I', data[4:8])[0]
        for i in range(min(n, 16)):
            off, size = struct.unpack('>II', data[8 + 20 * i + 8:8 + 20 * i + 16])
            slices.append(data[off:off + size])
    elif magic in (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe'):
        slices.append(data)
    else:
        return None
    stabs = 0
    for sl in slices:
        if sl[:4] != b'\xcf\xfa\xed\xfe':
            continue
        ncmds = struct.unpack('<I', sl[16:20])[0]
        off = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack('<II', sl[off:off + 8])
            if cmd == 0x2:   # LC_SYMTAB
                symoff, nsyms = struct.unpack('<II', sl[off + 8:off + 16])
                for i in range(nsyms):
                    t = sl[symoff + 16 * i + 4]
                    if t & 0xe0:
                        stabs += 1
            off += size
    return stabs


def parse_ranges(s):
    return [tuple(int(x) for x in r.split('-')) for r in s.split(',')]


HEXLINE = re.compile(rb'^[0-9a-fA-F :]{32,}$')
B64LINE = re.compile(rb'^[A-Za-z0-9+/=]{200,}$')


def text_dump(data):
    """A reason when the text looks like an encoded dump (a very long hex or base64 line, or a long run of hex lines), else None."""
    run = 0
    for ln in data.split(b'\n'):
        s = ln.strip()
        if len(s) > 1000 and re.fullmatch(rb'[0-9A-Za-z+/=,x \t]*', s):
            return 'a line of %d characters of hex or base64' % len(s)
        if B64LINE.match(s):
            return 'a base64 line of %d characters' % len(s)
        if HEXLINE.match(s):
            run += 1
            if run >= 64:
                return '64 or more lines of hex digits in a row'
        else:
            run = 0
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('root')
    ap.add_argument('--prov-scan')
    ap.add_argument('--fw-strings')
    ap.add_argument('--fw-words')
    ap.add_argument('--allow-skip', action='store_true')
    ap.add_argument('--user', action='append', default=[])
    ap.add_argument('--binary')
    ap.add_argument('--emit-hits')
    ap.add_argument('-v', action='store_true')
    try:
        a = ap.parse_args()
    except SystemExit as e:
        return 64 if e.code else 0
    root = os.path.abspath(a.root)
    if not os.path.isdir(root):
        print('not a directory:', root, file=sys.stderr)
        return 64
    R = Report(a.v)
    files = walk(root)
    print('tree: %d files (%d symlinks)' % (len(files), sum(1 for _, p in files if os.path.islink(p))))
    relset = {r for r, _ in files}

    # users to look for
    names = set(a.user)
    for n in (os.environ.get('USER'), os.environ.get('LOGNAME'), getpass.getuser()):
        if n:
            names.add(n)
    home = os.path.expanduser('~')
    short = sorted(n for n in names if len(n) < 4)
    names = sorted(n for n in names if len(n) >= 4)
    if short:
        R.line('INFO', 'user names shorter than 4 characters are not searched (too many false hits): %d' % len(short))

    # manifests
    mf = [r for r in read_list(os.path.join(root, OURS_LIST)) if len(r) >= 4]
    ours = {r[1]: r[0] for r in mf}
    notice = read_notice_list(os.path.join(root, NOTICE_LIST))
    blobs_rows = read_list(os.path.join(root, BLOBS_LIST))
    dir_rows = {r[1]: (int(r[2]), r[3]) for r in blobs_rows if r[0] == 'DIR' and len(r) >= 4}
    file_rows = {r[1]: r[2] for r in blobs_rows if r[0] == 'FILE' and len(r) >= 3}
    known = {r[0]: r[1] for r in read_list(os.path.join(root, BIN_LIST)) if len(r) >= 2}
    images = {r[0]: r[1] for r in read_list(os.path.join(root, IMG_LIST)) if len(r) >= 2}
    img_ok = 0
    omitted = {r[0] for r in read_list(os.path.join(root, OMIT_LIST))}
    listed = set(ours) | set(notice)

    # (i) accounting of the files: which are stock (an unlisted file in a directory whose hash matches)
    blob = {}
    bydir = collections.defaultdict(list)
    for rel, ab in files:
        if os.path.islink(ab):
            continue
        if rel not in listed and rel not in file_rows:
            bydir[os.path.dirname(rel) or '.'].append(rel)
    i_bad, stock = [], set()
    for d, rels in sorted(bydir.items()):
        items = []
        for rel in rels:
            blob[rel] = blob_id(open(os.path.join(root, rel), 'rb').read())
            items.append((os.path.basename(rel), blob[rel]))
        want = dir_rows.get(d)
        if want is None:
            i_bad += ['%s (in no manifest)' % r for r in rels]
        elif want != (len(items), dir_hash(items)):
            i_bad.append('%s: %d unlisted file(s), hash %s; the manifest has %d: an edited, added or missing stock file (files: %s)' % (
                d, len(items), dir_hash(items), want[0], ', '.join(os.path.basename(r) for r in rels[:12]) + (' ...' if len(rels) > 12 else '')))
        else:
            stock.update(rels)
    for d, (n, hsh) in sorted(dir_rows.items()):
        if d not in bydir:
            i_bad.append('%s: the manifest lists %d stock file(s) and the directory has none' % (d, n))
    for rel, want in sorted(file_rows.items()):
        if rel not in relset:
            i_bad.append('%s (listed in %s, not in the tree)' % (rel, BLOBS_LIST))
        elif blob_id(open(os.path.join(root, rel), 'rb').read()) != want:
            i_bad.append('%s (not the file that %s lists: edited?)' % (rel, BLOBS_LIST))
    for rel in sorted(notice):
        if rel not in relset:
            i_bad.append('%s (listed in %s, not in the tree)' % (rel, NOTICE_LIST))
    R.result('i', 'every file is accounted for by a manifest (QEMU directory hashes, project blob ids, the project list, our list)', len(i_bad), i_bad,
             '0 hits (%d stock files in %d directories, %d project or backport files by blob id, %d in the project list, %d in our list)' % (
                 len(stock), len(bydir), len(file_rows), len(notice), len(ours)))

    # one pass over all files: (a), (b), (c)
    a_hits, b_hits, a_allowed, a_chance = [], [], 0, []
    c_bad, big_info, nonstock_text = [], [], 0
    for rel, ab in files:
        if EXCL_RE.findall(rel.encode('utf-8', 'replace')):
            a_hits.append('%s (in the file name)' % rel)
        if rel in omitted:
            c_bad.append('%s (a prebuilt firmware blob that the export leaves out: %s)' % (rel, OMIT_LIST))
        if os.path.islink(ab):
            tgt = os.readlink(ab).encode('utf-8', 'replace')
            if USERS in tgt or home.encode() in tgt or any(n.encode().lower() in tgt.lower() for n in names):
                b_hits.append('%s (symlink target)' % rel)
            continue
        try:
            data = open(ab, 'rb').read()
        except OSError as e:
            R.line('INFO', 'unreadable: %s (%s)' % (rel, e))
            continue
        isbin = b'\0' in data[:8192]
        is_known_bin = False
        if isbin or rel in known or os.path.splitext(rel)[1].lower() in BIN_EXT:
            is_known_bin = known.get(rel) == (blob.get(rel) or blob_id(data))
        is_stock = rel in stock or is_known_bin
        # contents (a): a stock upstream binary (same path and git blob id as in QEMU) cannot hold our excluded sources;
        # a match inside one, for example in compressed data, is a chance match and is only reported as INFO
        body = data
        for rx, path in ALLOW:
            if rel == path:
                body, k = rx.subn(b'', body)
                a_allowed += k
        k = len(EXCL_RE.findall(body))
        if k and is_known_bin:
            a_chance.append('%s (%d chance match(es) inside a stock binary)' % (rel, k))
        elif k:
            a_hits.append('%s (%d in the content)' % (rel, k))
        # (b)
        k = data.count(USERS) + (data.count(home.encode()) if home not in ('', '/') else 0)
        for n in names:
            k += len(re.findall(re.escape(n.encode()), data, re.I))
        if k:
            b_hits.append('%s (%d)' % (rel, k))
        # (c)
        if rel in images:
            meta = png_meta_chunks(data)
            if hashlib.sha256(data).hexdigest() != images[rel]:
                c_bad.append('%s (documentation screenshot differs from %s)' % (rel, IMG_LIST))
            elif meta is None:
                c_bad.append('%s (documentation screenshot is not a well-formed PNG)' % rel)
            elif meta:
                c_bad.append('%s (documentation screenshot has metadata chunks: %s)' % (rel, ', '.join(meta)))
            else:
                img_ok += 1
            if len(data) > BIG:
                c_bad.append('%s (documentation screenshot over 1 MiB)' % rel)
            continue
        if is_known_bin:
            if len(data) > BIG:
                big_info.append('%s (%.1f MB, known stock binary)' % (rel, len(data) / 1048576))
            continue
        ext = os.path.splitext(rel)[1].lower()
        if ext in BIN_EXT:
            c_bad.append('%s (extension %s, not a known stock binary)' % (rel, ext))
        if isbin:
            c_bad.append('%s (binary, %d bytes, not a known stock binary)' % (rel, len(data)))
        elif not is_stock:
            nonstock_text += 1
            try:
                data.decode('utf-8')
            except UnicodeDecodeError:
                c_bad.append('%s (not valid UTF-8 text, %d bytes)' % (rel, len(data)))
            else:
                why = text_dump(data)
                if why:
                    c_bad.append('%s (looks like an encoded dump: %s)' % (rel, why))
        if len(data) > BIG:
            if is_stock:
                big_info.append('%s (%.1f MB, known stock file)' % (rel, len(data) / 1048576))
            else:
                c_bad.append('%s (%.1f MB, over 1 MiB and not a known stock file)' % (rel, len(data) / 1048576))
        if not is_stock:
            for mg, label in MAGICS:
                if data.startswith(mg):
                    c_bad.append('%s (magic: %s)' % (rel, label))
                    break
    R.result('a', 'excluded-source names in file names and contents', len(a_hits), a_hits,
             '0 hits (%d allowlisted phrase occurrence(s): the QEMU style-guide wording in docs/devel/style.rst)' % a_allowed if a_allowed else '0 hits')
    for x in a_chance:
        R.line('INFO', '     (a) ' + x)
    R.result('b', 'no home path or user name (%d name(s) searched, plus the home directory and the Mac user-folder prefix)' % len(names), len(b_hits), b_hits)
    R.result('c', 'no firmware/NAND/snapshot/dump/frame files, no unexplained binary, no file over 1 MiB that is not stock, no pc-bios blob',
             len(c_bad), c_bad,
             '0 hits (%d known stock binaries; %d documentation screenshots from %s; %d non-stock text files read as UTF-8; %d omitted blobs named in %s, none present)' % (
                 sum(1 for r in relset if r in known), img_ok, IMG_LIST, nonstock_text, len(omitted), OMIT_LIST))
    for b in big_info:
        R.line('INFO', '     (c) over 1 MiB: %s' % b)

    # (d)
    missing = [r[1] for r in mf if r[1] not in relset]
    stale = []
    d_bad = []
    ndone = 0
    for cls, p, nl, rng in [r[:4] for r in mf]:
        if p in missing:
            continue
        if cls == 'OURS-NEW' and (os.path.splitext(p)[1] in SRC_EXT or os.path.basename(p) in SRC_NAMES):
            head = b'\n'.join(open(os.path.join(root, p), 'rb').read().split(b'\n')[:60])
            ndone += 1
            if SPDX_OK not in head:
                d_bad.append('%s (no "%s" in the first 60 lines)' % (p, SPDX_OK.decode()))
    R.result('d', 'every whole-file entry of ours that is source-like has the GPL-2.0-or-later SPDX line', len(d_bad), d_bad,
             '0 hits (%d source-like files checked of %d manifest entries)' % (ndone, len(mf)))
    if missing:
        R.line('INFO', 'manifest entries whose file is not in the tree (removed from the release?): %d: %s' % (len(missing), ', '.join(missing[:8])))
    if not mf:
        R.failed += 1
        R.line('FAIL', '(d)/(g) %s is missing or empty: regenerate with scripts/gen-release-ours.py' % OURS_LIST)

    # (e)
    e_bad = []
    alldirs = [os.path.relpath(d, root) for d, _, _ in os.walk(root)]   # also empty directories
    for rel in [r for r, _ in files] + [d for d in alldirs if d != '.']:
        parts = rel.split('/')
        if '.git' in parts or parts[0] in ('build', '.cache') or '.cache' in parts or '__pycache__' in parts or parts[-1] in ('.DS_Store',) or rel.endswith('.pyc'):
            e_bad.append(rel)
    R.result('e', 'no .git, build/, .cache, pycache, .DS_Store', len(e_bad), e_bad)

    # (f)
    f_bad = [p for p in ('NOTICE', NOTICE_LIST, 'README.md', 'COPYING', 'README.rst', OURS_LIST, BLOBS_LIST, BIN_LIST, OMIT_LIST, KEEP_TABLE, IMG_LIST)
             if p not in relset]
    R.result('f', 'NOTICE, NOTICE-bes-qemu-files.txt, README.md, COPYING, README.rst and the manifests are present', len(f_bad), f_bad,
             '0 missing')

    # (g)
    nm = {}
    if a.prov_scan:
        try:
            nm = load_name_regexes(a.prov_scan)
        except Exception as e:
            R.line('FAIL', '(g) cannot read the name regexes from %s: %s' % (a.prov_scan, e))
            R.failed += 1
    fwtxt = open(a.fw_strings, errors='replace').read() if a.fw_strings else ''
    fw = None
    if a.fw_words:
        try:
            fw = FwWords(a.fw_words)
        except Exception as e:
            R.line('FAIL', '(g) cannot use the words file %s: %s' % (a.fw_words, e))
            R.failed += 1
    tot = collections.Counter()
    per = collections.defaultdict(collections.Counter)
    nscan, nhex6 = 0, 0
    for cls, p, nl, rng in [r[:4] for r in mf]:
        if p in missing:
            continue
        txt = open(os.path.join(root, p), 'rb').read().decode('utf-8', 'replace')
        lines = txt.splitlines()
        if rng != '-':
            if len(lines) != int(nl):
                stale.append(p)
                continue
            sel = []
            for lo, hi in parse_ranges(rng):
                sel += lines[lo - 1:hi]
            lines = sel
        h = Hits()
        scan_lines(lines, nm, fwtxt, fw, h)
        nscan += 1
        nhex6 += h.hex6
        for k, v in h.c.items():
            tot[k] += v
            per[p][k] += v
    if stale:
        R.failed += 1
        R.line('FAIL', '(g) %d manifest entr(y/ies) are stale (the line count changed after the manifest was generated; regenerate): %s' % (len(stale), ', '.join(stale[:6])))
    kt = load_keep_table(os.path.join(root, KEEP_TABLE))
    if kt is None:
        R.failed += 1
        R.line('FAIL', '(g) %s is missing: the hits cannot be decided (make it with scripts/gen-keep-table.py)' % KEEP_TABLE)
        keep, opn = {}, []
    else:
        keep, opn = kt
    outside, above, seen = [], [], collections.Counter()
    for p, c in sorted(per.items()):
        for k, v in sorted(c.items()):
            allowed = keep.get((p, k), 0)
            seen[k] += min(v, allowed)
            if allowed == 0:
                outside.append('%s: %s %d (not in the KEEP table)' % (p, k, v))
            elif v > allowed:
                above.append('%s: %s %d, the table allows %d' % (p, k, v, allowed))
    bad = outside + above
    t = sum(tot.values())
    R.result('g', 'firmware-derived scan over our lines (%d files/hunk sets scanned): hits outside the KEEP table or above its counts' % nscan,
             len(bad), bad,
             '0 hits outside the KEEP table (%d hit(s) seen, all of them listed in the table)' % t)
    nk = sum(seen.values())
    R.line('INFO', '     (g) KEEP summary: %d of %d hit(s) in %d file(s) are expected KEEP hits (%s); the table lists %d row(s), %d hit(s) in all'
           % (nk, t, len(per), ', '.join('%s %d' % (k, v) for k, v in sorted(seen.items()) if v) or 'none',
              len(keep), sum(keep.values())))
    R.line('INFO', '     (g) hex literals of 6 or more digits in our lines (suffixes and comments included): %d%s'
           % (nhex6, '' if fw is not None else ' (not compared with the images: no --fw-words)'))
    R.line('INFO', '     (g) OWNER-PUBLISHED: %d hardware-model symbol(s) in %d file(s), %d lines, listed in scripts/keep-hits.tsv; '
           'the owner decided on 2026-11-15 and 2026-11-26 that they are published; they are counted, not scrubbed' % (len(opn), len({o[0] for o in opn}), sum(o[2] for o in opn)))
    for kind in sorted({o[3] for o in opn}):
        sel = [o for o in opn if o[3] == kind]
        R.line('INFO', '         %s: %d symbol(s), %d lines in %s' % (kind, len(sel), sum(o[2] for o in sel), ', '.join(sorted({o[0] for o in sel}))))
    gone = sorted({o[0] for o in opn if o[0] not in relset})
    if gone:
        R.line('INFO', '     (g) OWNER-PUBLISHED files not in the tree (removed?): %s' % ', '.join(gone))
    if a.emit_hits:
        with open(a.emit_hits, 'w', encoding='utf-8') as f:
            f.write('# hits of check (g) for scripts/gen-keep-table.py (--scan). %s\n' % (
                'complete: no scan was skipped' if (nm and fw is not None) else 'INCOMPLETE: a scan was skipped (see the output of the run)'))
            f.write('path\tkind\tcount\n')
            for p, c in sorted(per.items()):
                for k, v in sorted(c.items()):
                    f.write('%s\t%s\t%d\n' % (p, k, v))
    if not nm:
        R.skip('firmware names', '(g) firmware-name and release/symbol-comment patterns were NOT run (no --prov-scan FILE): the count above lacks those two kinds')
    if fw is None and not fwtxt:
        R.skip('string literals', '(g) string literals were NOT compared with the firmware strings (no --fw-words FILE)')
    if fw is None:
        R.skip('hex literals and comments', '(g) hex literals of 6 or more digits were NOT compared with the 32-bit words of the images, and comment text was NOT '
               'compared with the printable strings (no --fw-words FILE)')

    # (h)
    if a.binary:
        data = open(a.binary, 'rb').read()
        k = len(EXCL_RE.findall(data))
        hp = data.count(USERS) + (data.count(home.encode()) if home not in ('', '/') else 0)
        un = sum(len(re.findall(re.escape(n.encode()), data, re.I)) for n in names)
        det = ['excluded names %d, home path %d, user name %d' % (k, hp, un)] if k + hp + un else []
        stabs = macho_unfinished(a.binary)
        if stabs:
            det.append('not a finished binary: %d debug-map symbol entries are still in it (they hold absolute build paths); run scripts/finish-binary.sh' % stabs)
        if stabs is not None and sys.platform == 'darwin':
            try:
                r = subprocess.run(['codesign', '--verify', '--strict', a.binary], capture_output=True, text=True, timeout=120)
                if r.returncode != 0:
                    det.append('code signature does not verify (%s); run scripts/finish-binary.sh' % (r.stderr.strip().splitlines() or ['no message'])[0])
            except (OSError, subprocess.SubprocessError) as e:
                R.line('INFO', '     (h) codesign could not be run: %s' % e)
        R.result('h', 'finished binary %s: excluded names, home paths, user name, debug map, signature' % os.path.basename(a.binary),
                 len(det), det, '0 hits' + ('' if stabs is not None else ' (not a Mach-O file: the debug-map and signature tests were skipped)'))
    print('\nSUMMARY: %d check(s) failed' % R.failed)
    if R.skipped:
        print('INCOMPLETE: %d scan(s) were skipped (%s)%s' % (len(R.skipped), '; '.join(R.skipped),
              ': allowed by --allow-skip' if a.allow_skip else ': give --prov-scan and --fw-words, or --allow-skip'))
    if R.failed:
        return 1
    if R.skipped and not a.allow_skip:
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
