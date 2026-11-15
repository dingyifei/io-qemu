#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""S4: generate plain-data range tables (C) for the snapshot blob from clang record layouts.
usage: gen_tables.py <build dir> <hw/arm file.c> <root record>... [--out file.inc] [--census file.txt]
Per root record: byte ranges of plain-data leaves (no pointers, no host-object structs), QEMUTimer* leaf offsets, ptimer_state* leaf offsets."""
import sys, re, os, subprocess, json, collections, hashlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
SRC = None   # source tree, set in main() from env SRC (default: parent of the build dir)
import layout

SCALAR = {'_Bool':1,'char':1,'signed char':1,'unsigned char':1,'uint8_t':1,'int8_t':1,'short':2,'unsigned short':2,'uint16_t':2,'int16_t':2,
 'int':4,'unsigned int':4,'uint32_t':4,'int32_t':4,'float':4,'long':8,'unsigned long':8,'long long':8,'unsigned long long':8,
 'uint64_t':8,'int64_t':8,'double':8,'size_t':8,'ssize_t':8,'hwaddr':8,'ram_addr_t':8,'target_ulong':4,'bool':1}
SKIP_SCALAR_TYPES = {'qemu_irq','Int128'}   # qemu_irq is a pointer typedef

PTR_TYPES = set()

def probe_sizes(build, cfile, types):
    """sizeof() of unknown scalar typedef names via wrapper records appended to a copy of the TU."""
    types = sorted(types)
    if not types: return {}
    src = open(os.path.join(SRC, 'hw', 'arm', cfile)).read()
    src += '\n' + ''.join('struct __s4w_%d { %s x; };\nstruct __s4p_%d { char x[1 + (__builtin_classify_type(*(%s *)0) == 5)]; };\n' % (i, t, i, t) for i, t in enumerate(types))
    probe = '__s4_probe_' + cfile
    open(os.path.join(SRC, 'hw', 'arm', probe), 'w').write(src)
    try:
        cc = json.load(open(os.path.join(build, 'compile_commands.json')))
        e = [x for x in cc if x['file'].endswith('hw/arm/' + cfile)][0]
        cmd = e['command'].split(' -MD ')[0] + ' -Xclang -fdump-record-layouts-complete -w -o /dev/null -c ' + os.path.join(SRC, 'hw', 'arm', probe)
        r = subprocess.run(cmd, shell=True, cwd=build, capture_output=True, text=True)
    finally:
        os.unlink(os.path.join(SRC, 'hw', 'arm', probe))
    recs = layout.parse_text(r.stdout) if hasattr(layout, 'parse_text') else None
    out = {}
    cur = None; curp = None
    for ln in r.stdout.splitlines():
        m = re.search(r'struct __s4w_(\d+)$', ln)
        if m: cur = int(m.group(1)); continue
        m = re.search(r'struct __s4p_(\d+)$', ln)
        if m: curp = int(m.group(1)); continue
        m = layout.SIZEOF.match(ln)
        if m and cur is not None: out[types[cur]] = int(m.group(1)); cur = None
        elif m and curp is not None:
            if int(m.group(1)) == 2: PTR_TYPES.add(types[curp])
            curp = None
    return out

def main():
    args = sys.argv[1:]
    out = census = None
    if '--out' in args: i = args.index('--out'); out = args[i+1]; del args[i:i+2]
    if '--census' in args: i = args.index('--census'); census = args[i+1]; del args[i:i+2]
    asserts = None
    if '--asserts' in args: i = args.index('--asserts'); asserts = args[i+1]; del args[i:i+2]
    build, cfile, roots = args[0], args[1], args[2:]
    global SRC
    SRC = os.path.abspath(os.environ.get('SRC') or os.path.join(build, '..'))
    lay = os.path.join(os.environ['S4_LAYOUTS'], cfile + '.layout')   # S5: directory of dump_layouts.py output (was a fixed lane path)
    recs = layout.parse(lay)
    # collect unknown scalar-ish types
    unknown = set()
    def base_of(t): return re.sub(r'(\[\d+\])+$', '', t).strip()
    for r in recs.values():
        for off, bit, typ, name, path in r.leaves:
            if '*' in typ: continue
            b = base_of(typ)
            if b in SCALAR or b in recs or b.startswith('struct ') or b.startswith('union ') or '(unnamed' in b: continue
            unknown.add(b)
    sizes = dict(SCALAR); sizes.update(probe_sizes(build, cfile, unknown))
    # struct-typed names print with or without the 'struct ' prefix; also resolve typedef names via probe
    def rec_for(b):
        if b in recs: return recs[b]
        if b.startswith('struct ') and b[7:] in recs: return recs[b[7:]]
        if b.startswith('union ') and b[6:] in recs: return recs[b[6:]]
        return None
    census_rows = collections.Counter()
    heaps = []; census_anon = []; leafrows = []
    problems = []
    visited = set()
    members = []   # S5 D1: one row per leaf or excluded member of every visited record: (offset, size, disposition, path); goes into the table input hash
    def expand(name, base, prefix, ranges, timers, ptimers, ptrs):
        r = recs[name]
        visited.add(name)
        offmap = {pp: oo for oo, bb, tt, ff, pp in r.leaves}
        for off, bit, typ, fn, path in r.leaves:
            o = base + off
            full = prefix + path
            dims = re.findall(r'\[(\d+)\]', typ)
            n = 1
            for d in dims: n *= int(d)
            b = base_of(typ)
            if '*' in typ:
                if b.replace(' ', '') in ('QEMUTimer*',) or re.match(r'^QEMUTimer \*(\[\d+\])*$', typ):
                    for i in range(n): timers.append((o + 8 * i, full + ('[%d]' % i if n > 1 else '')))
                    members.append((o, 8 * n, 'timer', full))
                elif re.match(r'^ptimer_state \*(\[\d+\])*$', typ):
                    for i in range(n): ptimers.append((o + 8 * i, full))
                    members.append((o, 8 * n, 'ptimer', full))
                elif typ == 'uint32_t *' and fn == 'regs' and (path[:-4] + 'size') in offmap:
                    heaps.append((o, base + offmap[path[:-4] + 'size'], full))
                    members.append((o, 8 * n, 'heap', full))
                else:
                    ptrs.append((o, typ, full))
                    members.append((o, 8 * n, 'skipped-pointer', full))
                continue
            if b in SKIP_SCALAR_TYPES:
                members.append((o, (8 if b == 'qemu_irq' else 16) * n, 'skipped-' + b, full)); continue
            if b in PTR_TYPES:
                ptrs.append((o, typ + ' [typedef of a pointer type]', full)); members.append((o, 8 * n, 'skipped-pointer', full)); continue
            rr = rec_for(b)
            if rr is not None and rr.name in layout.OPAQUE:
                members.append((o, (rr.size or 0) * n, 'excluded-host-object', full)); continue
            if rr is not None and rr.size:
                for i in range(n): expand(rr.name, o + i * rr.size, full + ('[%d].' % i if n > 1 else '.'), ranges, timers, ptimers, ptrs)
                continue
            if b in sizes:
                sz = sizes[b]
                if bit is not None:
                    ranges.append((o, max(1, bit[1] // 8 + 1))); leafrows.append((o, max(1, bit[1] // 8 + 1), full)); members.append((o, max(1, bit[1] // 8 + 1), 'saved-bitfield', full))
                else:
                    ranges.append((o, sz * n)); leafrows.append((o, sz * n, full)); members.append((o, sz * n, 'saved', full))
                continue
            if 'IOMMUNotifier' in typ or 'union' in typ.split('(')[0]:
                members.append((o, 0, 'excluded-union-or-notifier', full)); continue
            if '(unnamed struct' in typ and dims:
                # array of anonymous structs: extent = up to the next leaf offset (or record end); plain by inspection in the census
                nxt = sorted([oo for oo, bb, tt, ff, pp in r.leaves if oo > off] + [r.size])[0]
                ranges.append((o, nxt - off)); census_anon.append((full, typ[:40], nxt - off)); members.append((o, nxt - off, 'saved-anon-array', full))
                continue
            problems.append((full, typ)); members.append((o, 0, 'UNRESOLVED', full))
    text = ['/* GENERATED by scripts/s4-tables/gen_tables.py from clang record layouts; do not edit. */']
    cens = []
    for root in roots:
        ranges = []; timers = []; ptimers = []; ptrs = []; del heaps[:]; del leafrows[:]; del members[:]; visited.clear()
        expand(root, 0, '', ranges, timers, ptimers, ptrs)
        # S5 table input hash: every record the expansion visited, normalised (field offsets, types, names, opaque members, record size);
        # source file paths and line numbers of anonymous records are not part of it
        def nrm(t): return re.sub(r'at [^)]*\)', 'at X)', t)
        inp = ['S5-GEN-1 root %s' % root]
        for rn in sorted(visited):
            rr = recs[rn]
            inp.append('record %s size=%s align=%s' % (rn, rr.size, rr.align))
            inp += ['  leaf %d %s %s %s %s' % (o, b, nrm(t), n, nrm(pp)) for o, b, t, n, pp in rr.leaves]
            inp += ['  top %d %s' % (o, f) for o, f in rr.top]
            inp += ['  opaque %d %s %s %s' % (o, nrm(t), f, nrm(pp)) for o, t, f, pp in rr.opaque]
        # S5 D1: the complete member list of the root (name, offset, size, what the table does with it) is part of the hash input, so a member added
        # anywhere, padding included, changes the hash; build-gate: check_tables.sh regenerates and compares
        inp += ['member %d %d %s %s' % (o, sz, d, nrm(pp)) for o, sz, d, pp in sorted(members)]
        ihash = hashlib.sha256(('\n'.join(inp) + '\n').encode()).hexdigest()
        if asserts is not None:
            rr = recs[root]
            al = ['/* SPDX-License-Identifier: GPL-2.0-or-later */',
                  '/* S5: build-time layout guard for %s (generated; the tables in s4_tables.inc were made from this layout) */' % root,
                  '_Static_assert(sizeof(struct %s) == %d, "S4/S5: struct %s changed size; regenerate hw/arm/s4_tables.inc with scripts/s4-tables/gen_all.sh");' % (root, rr.size, root)]
            seen = set()
            for o, b, t, n, pp in rr.leaves:
                if pp == n and b is None and n not in seen and re.match(r'^[A-Za-z_][A-Za-z_0-9]*$', n):
                    seen.add(n); al.append('_Static_assert(offsetof(struct %s, %s) == %d, "S4/S5: %s.%s moved; regenerate hw/arm/s4_tables.inc");' % (root, n, o, root, n))
            for o, f in rr.top:
                if f not in seen:
                    seen.add(f); al.append('_Static_assert(offsetof(struct %s, %s) == %d, "S4/S5: %s.%s moved; regenerate hw/arm/s4_tables.inc");' % (root, f, o, root, f))
            for o, t, f, pp in rr.opaque:
                if pp == f and f and f not in seen and re.match(r'^[A-Za-z_][A-Za-z_0-9]*$', f):
                    seen.add(f); al.append('_Static_assert(offsetof(struct %s, %s) == %d, "S4/S5: %s.%s moved; regenerate hw/arm/s4_tables.inc");' % (root, f, o, root, f))
            open(asserts, 'a').write('\n'.join(al) + '\n')
        text.append('/* S4_INPUT %s %s */' % (root, ihash))
        ranges.sort()
        merged = []
        for o, l in ranges:
            if merged and o <= merged[-1][0] + merged[-1][1]:
                e = max(merged[-1][0] + merged[-1][1], o + l); merged[-1] = (merged[-1][0], e - merged[-1][0])
            else: merged.append((o, l))
        tot = sum(l for o, l in merged)
        open(os.path.join(os.path.dirname(census) if census else '.', 'map-%s.tsv' % root), 'w').write(''.join('%d\t%d\t%s\n' % r for r in sorted(leafrows)))
        text.append('/* %s: size %d, %d ranges (%d bytes), %d timers, %d ptimers */' % (root, recs[root].size, len(merged), tot, len(timers), len(ptimers)))
        text.append('static const S4Range s4_ranges_%s[] = {%s};' % (root, ','.join('{%d,%d}' % m for m in merged)))
        text.append('static const uint32_t s4_timers_%s[] = {%s};' % (root, ','.join(str(o) for o, _ in sorted(timers)) or '0'))
        text.append('static const uint32_t s4_ptimers_%s[] = {%s};' % (root, ','.join(str(o) for o, _ in sorted(ptimers)) or '0'))
        text.append('static const S4Heap s4_heap_%s[] = {%s};' % (root, ','.join('{%d,%d}' % (a, b) for a, b, _ in heaps) or '{0,0}'))
        text.append('#define S4_%s_SIZE %d' % (root, recs[root].size))
        text.append('static void s4_reg_%s(const char *name, void *base)\n{\n    s4_register_table(name, base, S4_%s_SIZE, s4_ranges_%s, %d, s4_timers_%s, %d, s4_ptimers_%s, %d, s4_heap_%s, %d);\n}' % (root, root, root, len(merged), root, len(timers), root, len(ptimers), root, len(heaps)))
        text.append('#define S4_%s_NR %d\n#define S4_%s_NT %d\n#define S4_%s_NP %d\n#define S4_%s_NH %d' % (root, len(merged), root, len(timers), root, len(ptimers), root, len(heaps)))
        cens.append('== %s size=%d ranges=%d bytes=%d timers=%d ptimers=%d' % (root, recs[root].size, len(merged), tot, len(timers), len(ptimers)))
        for a, b, t in heaps: cens.append('  heap   +%d len@+%d %s' % (a, b, t))
        for o, t in sorted(timers): cens.append('  timer  +%d %s' % (o, t))
        for o, t in sorted(ptimers): cens.append('  ptimer +%d %s' % (o, t))
        for o, t, p in ptrs: cens.append('  ptr    +%d %s %s' % (o, t, p))
    for a in census_anon: cens.append('  anon-array-as-plain %s %s bytes=%d' % a)
    if problems:
        cens.append('UNRESOLVED leaf types:'); cens += ['  %s : %s' % p for p in problems[:200]]
    if out: open(out, 'w').write('\n'.join(text) + '\n')
    if census: open(census, 'w').write('\n'.join(cens) + '\n')
    print('\n'.join(l for l in cens if l.startswith('==') or l.startswith('UNRES')))
    print(len(problems), 'unresolved leaves')
if __name__ == '__main__':
    main()
