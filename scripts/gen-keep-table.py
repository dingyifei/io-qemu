#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate scripts/keep-hits.tsv, the table of expected KEEP hits that check (g) of scripts/check-release.py decides against.

Check (g) scans our own lines for patterns that can point at firmware-derived content. Some hits are known and accepted
(a string compare against one of our own option words, a SHA-256 round constant, ...). This script writes the table the
check reads. The table holds NO hit text and no firmware value: only
  [KEEP]                  path, check kind, expected count, why (a generic class)
  [OWNER-PUBLISHED]       path, symbol, line count, kind: register-level behaviour models, board wiring, the BLE controller
                          exchange-memory model, GPU/format tables and the chip models (chip reset, second-image boot, third
                          DMA instance, NOR remap); listed and counted, not scrubbed: the owner decided on 2026-11-15 that the
                          models listed then are published, and on 2026-11-26 the same for the chip models (kind "chip model
                          (2026-11-26)"). A listed block may have been edited since it was listed.

It runs from a checkout of the public repository with no private input: with no input option it carries the rows of the
table that is already there forward (the KEEP rows as they are, the OWNER-PUBLISHED symbols re-measured in --tree).
Options change what is rebuilt:
  --scan FILE   the hits that check-release.py wrote with --emit-hits, made with ALL its inputs (--prov-scan and --fw-words;
                a scan that says INCOMPLETE is refused unless --allow-incomplete). The KEEP section is then made from exactly
                these rows (path, kind, count). The reason class of a row comes from --hits when the audit has a KEEP row for
                the same path and kind; a row that no audit explains gets the class "LISTED BY COUNT, NOT YET READ".
  --hits FILE   audit hit table(s) (several allowed), tab separated with a header line: file, line_range, hits, class_of_hit,
                action, reason. Rows with action KEEP are used: the class is mapped to the check kind of check-release.py.
                Without --scan the KEEP section is made from these rows alone.
  --open FILE   list of register-level and GPU/format symbols (several allowed; they are merged): file, symbol, kind
                [, recorded_span, recorded_lines]. Without --open the symbols of the existing table are used.
                symbol is a function name, the name of an array table, "func/var" for a static table inside a function, "*" for
                a whole file, or "L<first>-<last>" for a line range. Without --open the symbols of the existing table are used.
                The current line count of each symbol is measured in --tree (a function from its definition line to the
                closing brace; a table from its declaration to the closing "};" or the same line).
  --drop FILE   rows (file, symbol) to leave out of the OWNER-PUBLISHED list, with a reason in the third column (for example a name
                that is not a real symbol, or a table inside a symbol that is already listed)

Usage
  gen-keep-table.py [--scan HITS.tsv] [--hits AUDIT.tsv ...] [--open OPEN.tsv ...] [--drop DROP.tsv] [--tree .]
                    [--out scripts/keep-hits.tsv] [--check]
  --check writes nothing; it exits 1 when the file on disk differs from what would be written.
A symbol that is not found in the tree is an error (exit 2). A measured count that differs from the recorded one is
printed as a note (the tree was edited since the audit) and the measured count is used.
"""
import argparse
import collections
import csv
import os
import re
import sys

# class_of_hit (prefix match) -> kind of check (g)
KIND = [
    ('string-match', 'string-match calls'),
    ('address in a firmware window', 'fw-window address'),
    ('address in the BT RAM window (0x68, unaligned)', 'btram-window address'),
    ('byte-table line', 'byte-table lines'),
    ('string literal also found', 'literals found in the firmware'),
    ('firmware-image string literal', 'literals found in the firmware'),
    ('hex literal', 'hex literals found in the firmware words'),
    ('comment text', 'comment text found in the firmware strings'),
]
# the class "table declaration" is not counted by check (g); it is left out of the table on purpose.

# reason text (substring, lower case) -> generic class written into the table
WHY = [
    ('owner-waived (central', 'OWNER-WAIVED (central, 2026-11-15)'),
    ('gpu format codes in docs', 'generic constants, and GPU format codes and the audio block base (hardware model) named in the documentation'),
    ('gpu host test values', 'GPU format codes, GPU state values and SoC windows (hardware model), float bit patterns, synthetic pens and colours of the host test'),
    ('gpu format code', 'GPU format codes, GPU state values and SoC windows (hardware model; owner decision 2026-11-15: published)'),
    ('audio chip register', 'chip register of the audio block (hardware model; owner decisions 2026-11-15 and 2026-11-26)'),
    ('ota sender', 'OWNER-WAIVED (central, 2026-11-15): the firmware package sender of the virtual central, and our own log and error text'),
    ('open owner question', 'owner decision 2026-11-15: published (hardware model, listed only)'),
    ('firmware log line', 'FIRMWARE LOG LINE QUOTED IN A COMMENT (to be removed, not accepted)'),
    ('firmware address not listed', 'FIRMWARE ADDRESS NOT YET ON THE OWNER-PUBLISHED LIST (see the notes of the release)'),
    ('peripheral addresses', 'firmware peripheral addresses: some on the OWNER-PUBLISHED list, some not (see the notes of the release)'),
    ('ota package schema', 'vendor OTA package schema names (interop; owner decision 2026-11-15: kept)'),
    ('arm memory map', 'standard Arm memory map (SRAM and peripheral region bases)'),
    ('crc-32', 'public standard constants (CRC-32, littlefs)'),
    ('generic constants', 'generic constants (masks, sizes, round numbers, synthetic test values)'),
    ('generic english', 'generic English wording (also found in the firmware strings by chance)'),
    ('generic words:', 'generic words (HTTP headers, our own JSON keys, error wording)'),
    ('sha-256', 'public standard constants (SHA-256)'),
    ('aes', 'public standard constants (AES)'),
    ('register-trace', 'generic trace text'),
    ('option keyword', 'our own option, protocol or environment words'),
    ('command-line option', 'our own option, protocol or environment words'),
    ('scenario', 'our own scenario-file keywords'),
    ('synthetic', 'synthetic test value'),
    ('parser error wording', 'generic error wording'),
    ('hexadecimal digit', 'generic text'),
    ('empty script', 'generic text'),
    ('mach-o', 'names of the emulator executable itself'),
    ('read-only pc hook', 'generic debug text'),
]


def kind_of(cls):
    for pre, k in KIND:
        if cls.startswith(pre):
            return k
    return None


def why_of(reason):
    r = reason.lower()
    for sub, w in WHY:
        if sub in r:
            return w
    return 'KEEP row of the audit'


def read_tsv(path):
    with open(path, encoding='utf-8', newline='') as f:
        return list(csv.DictReader(f, delimiter='\t'))


# ---- measuring a symbol -------------------------------------------------------------------------------------------

def strip_code(lines):
    """Per line, the code with comments, string and character literals blanked (so braces in them do not count)."""
    out = []
    in_c = False
    for l in lines:
        s = []
        i = 0
        while i < len(l):
            two = l[i:i + 2]
            if in_c:
                if two == '*/':
                    in_c = False
                    i += 2
                else:
                    i += 1
                continue
            if two == '/*':
                in_c = True
                i += 2
            elif two == '//':
                break
            elif l[i] in '"\'':
                q = l[i]
                i += 1
                while i < len(l) and l[i] != q:
                    i += 2 if l[i] == '\\' else 1
                i += 1
                s.append(' ')
            else:
                s.append(l[i])
                i += 1
        out.append(''.join(s))
    return out


def measure(lines, code, sym, kind):
    """(first line, last line) 1-based of the definition of sym (a function, else an array table), or None."""
    pat = re.compile(r'^[A-Za-z_][^;=]*\b%s\s*\(' % re.escape(sym))
    for i, c in enumerate(code):
        if not pat.match(c):
            continue
        j = i
        while j < len(code) and '{' not in code[j] and ';' not in code[j]:
            j += 1
        if j >= len(code) or ';' in code[j].split('{')[0]:
            continue
        depth = 0
        k = j
        while k < len(code):
            depth += code[k].count('{') - code[k].count('}')
            if depth <= 0 and '}' in code[k]:
                return i + 1, k + 1
            k += 1
    pat = re.compile(r'^\s*(static\s+)?(const\s+)?[A-Za-z_][A-Za-z0-9_ ]*\b%s\s*\[\s*\]\s*=' % re.escape(sym))
    for i, c in enumerate(code):
        if pat.match(c):
            depth = c.count('{') - c.count('}')
            j = i
            while depth > 0 and j + 1 < len(code):
                j += 1
                depth += code[j].count('{') - code[j].count('}')
            return i + 1, j + 1
    return None


def measure_symbol(lines, code, sym, kind):
    """measure() plus the forms "*" (whole file), "L<a>-<b>" and "func/var" (a static table inside a function)."""
    if sym == '*':
        n = len(lines) - (1 if lines and lines[-1] == '' else 0)
        return 1, n
    m = re.fullmatch(r'L(\d+)-(\d+)', sym)
    if m:
        return int(m.group(1)), int(m.group(2))
    if '/' in sym:
        fn, var = sym.split('/', 1)
        r = measure(lines, code, fn, kind)
        if not r:
            return None
        sub = measure(lines[r[0] - 1:r[1]], code[r[0] - 1:r[1]], var, kind)
        if not sub:
            return None
        return r[0] + sub[0] - 1, r[0] + sub[1] - 1
    return measure(lines, code, sym, kind)


def read_table(path):
    """(keep {(path, kind): (count, why)}, open [(path, symbol, lines, kind)]) of an existing keep-hits.tsv."""
    keep, opn, sec = {}, [], None
    if not os.path.exists(path):
        return keep, opn
    for l in open(path, encoding='utf-8'):
        l = l.rstrip('\n')
        if l.startswith('['):
            sec = l.strip()
            continue
        if not l.strip() or l.startswith('#'):
            continue
        f = l.split('\t')
        if sec == '[KEEP]' and len(f) >= 4:
            keep[(f[0], f[1])] = (int(f[2]), f[3])
        elif sec == '[OWNER-PUBLISHED]' and len(f) >= 4:
            opn.append((f[0], f[1], int(f[2]), f[3]))
    return keep, opn


def read_rows(path):
    """Rows of a tab separated file with or without a header line; a '#' line is a comment."""
    rows = []
    for l in open(path, encoding='utf-8'):
        l = l.rstrip('\n')
        if l.strip() and not l.startswith('#'):
            rows.append(l.split('\t'))
    if rows and rows[0][0] in ('file', 'path'):
        rows = rows[1:]
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--hits', action='append', default=[])
    ap.add_argument('--scan')
    ap.add_argument('--allow-incomplete', action='store_true')
    ap.add_argument('--open', action='append', default=[])
    ap.add_argument('--drop')
    ap.add_argument('--tree', default='.')
    ap.add_argument('--out', default='scripts/keep-hits.tsv')
    ap.add_argument('--check', action='store_true')
    a = ap.parse_args()

    old_keep, old_open = read_table(a.out)

    # ---- KEEP section
    audit = collections.Counter()
    why = {}
    skipped = collections.Counter()
    for h in a.hits:
        for r in read_tsv(h):
            if r['action'] != 'KEEP':
                continue
            k = kind_of(r['class_of_hit'])
            if k is None:
                skipped[r['class_of_hit']] += int(r['hits'])
                continue
            key = (r['file'], k)
            audit[key] += int(r['hits'])
            w = why_of(r['reason'])
            if key in why and why[key] != w:
                w = 'several classes (see the audit)'
            why[key] = w
    keep = {}
    if a.scan:
        head = open(a.scan, encoding='utf-8').read().split('\n', 1)[0]
        if 'INCOMPLETE' in head and not a.allow_incomplete:
            print('refused: %s was made by an incomplete run (%s): run scripts/check-release.py with --prov-scan and --fw-words' % (a.scan, head), file=sys.stderr)
            return 2
        for r in read_rows(a.scan):
            key = (r[0], r[1])
            keep[key] = (int(r[2]), why.get(key) or (old_keep.get(key) or (0, 'LISTED BY COUNT, NOT YET READ'))[1])
    elif a.hits:
        keep = {k: (n, why[k]) for k, n in audit.items()}
    else:
        keep = dict(old_keep)

    # ---- OWNER-PUBLISHED section
    spec = []
    if a.open:
        for f in a.open:
            for r in read_rows(f):
                if len(r) < 3:
                    print('bad row in %s: %r' % (f, r), file=sys.stderr)
                    return 2
                spec.append((r[0], r[1], r[2], r[4] if len(r) > 4 else '-'))
    else:
        spec = [(p, s, k, str(n)) for p, s, n, k in old_open]
    drop = {}
    if a.drop:
        for r in read_rows(a.drop):
            drop[(r[0], r[1])] = r[2] if len(r) > 2 else ''
    rows, notes, seen = [], [], set()
    for f, s, k, rec in spec:
        if (f, s) in drop or (f, s) in seen:
            continue
        seen.add((f, s))
        p = os.path.join(a.tree, f)
        if not os.path.exists(p):
            print('missing file in tree: %s' % f, file=sys.stderr)
            return 2
        lines = open(p, encoding='utf-8', errors='replace').read().split('\n')
        code = strip_code(lines)
        m = measure_symbol(lines, code, s, k)
        if not m:
            print('symbol not found: %s %s' % (f, s), file=sys.stderr)
            return 2
        n = m[1] - m[0] + 1
        if rec not in ('-', str(n)):
            notes.append('%s %s: measured %d lines, recorded %s' % (f, s, n, rec))
        rows.append((f, s, n, k, m))
    # a row whose lines lie inside another row of the same file is counted there: leave it out (and say so)
    kept = []
    for r in rows:
        inner = [o for o in rows if o is not r and o[0] == r[0] and o[4][0] <= r[4][0] and r[4][1] <= o[4][1]
                 and (o[4] != r[4] or rows.index(o) < rows.index(r))]
        if inner:
            notes.append('%s %s lies inside %s and is counted there' % (r[0], r[1], inner[0][1]))
        else:
            kept.append(r)
    rows = [r[:4] for r in kept]
    for (f, s), why_ in sorted(drop.items()):
        notes.append('left out of the OWNER-PUBLISHED list: %s %s (%s)' % (f, s, why_))

    out = ['# SPDX-License-Identifier: GPL-2.0-or-later',
           '# Expected hits of check (g) of scripts/check-release.py. Generated by scripts/gen-keep-table.py; do not edit by hand.',
           '# The check FAILS on a hit in a file or of a kind that is not listed, and on a count above the one listed here.',
           '# No hit text and no firmware value is in this file: path, kind of hit, count, and a generic reason class.',
           '[KEEP]',
           '# path\tkind\tcount\twhy']
    for (p, k), (n, w) in sorted(keep.items()):
        out.append('%s\t%s\t%d\t%s' % (p, k, n, w))
    out += ['[OWNER-PUBLISHED]',
            '# Register-level behaviour models, board wiring, the BLE controller exchange-memory model, GPU/format tables and the chip models',
            '# (chip reset, second-image boot, third DMA instance, NOR remap) that were written from reading firmware and device logs: listed',
            '# and counted, not scrubbed. The owner decided on 2026-11-15 that the models listed then are published, and on 2026-11-26 the',
            '# same for the chip models (kind "chip model (2026-11-26)"). A listed block may have been edited since it was listed (the NAND DMA',
            '# block was, for the third DMA instance); the line count is measured in the current tree. A symbol is a function, an array table,',
            '# "func/var" (a static table inside a function), "*" (the whole file) or "L<first>-<last>" (a line range, kept as written: when',
            '# code above it moves, the range is updated through --open).',
            '# path\tsymbol\tlines\tkind']
    for p, s, n, k in sorted(rows):
        out.append('%s\t%s\t%d\t%s' % (p, s, n, k))
    text = '\n'.join(out) + '\n'

    for n in notes:
        print('note:', n, file=sys.stderr)
    if skipped:
        print('note: not counted by check (g), left out: ' + ', '.join('%s %d' % (k, v) for k, v in sorted(skipped.items())), file=sys.stderr)
    if a.check:
        cur = open(a.out, encoding='utf-8').read() if os.path.exists(a.out) else None
        if cur != text:
            print('stale: %s differs from what would be written' % a.out, file=sys.stderr)
            return 1
        print('keep table is current: %d KEEP rows, %d open-owner symbols' % (len(keep), len(rows)))
        return 0
    with open(a.out, 'w', encoding='utf-8') as f:
        f.write(text)
    print('wrote %s: %d KEEP rows (%d hits), %d open-owner symbols (%d lines)' % (
        a.out, len(keep), sum(n for n, _ in keep.values()), len(rows), sum(r[2] for r in rows)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
