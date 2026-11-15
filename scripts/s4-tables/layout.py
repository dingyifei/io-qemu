#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""S4: parse `clang -Xclang -fdump-record-layouts-complete` output into records with flattened leaf fields."""
import re, sys, collections

FIELD = re.compile(r'^\s*(\d+)(?::(\d+)-(\d+))?\s+\|(\s*)(.*\S)\s*$')
SIZEOF = re.compile(r'^\s*\|\s*\[sizeof=(\d+), align=(\d+)')
HDR = re.compile(r'^\*\*\* Dumping AST Record Layout')

# record type names whose children are never saved (host objects / QOM bases / sync primitives / memory map objects)
OPAQUE = {
 'Object','ObjectClass','DeviceState','BusState','SysBusDevice','I2CSlave','I2CBus','MemoryRegion','AddressSpace',
 'QemuMutex','QemuCond','QemuThread','QemuEvent','QemuSemaphore','QemuLockCnt','Notifier','QEMUTimer','Clock',
 'ARMv7MState','ARMCPU','NVICState','SysTickState','CPUState','GQueue','GList','GArray','GHashTable','GString',
 'QEMUBH','CharBackend','Chardev','Error','QemuOptsList','QemuOpts','NotifierList','NotifierWithReturn',
 'QLIST_HEAD','pthread_mutex_t','pthread_cond_t','pthread_t','MemoryRegionSection','FlatView','IOMMUMemoryRegion',
 'ResettableState','DeviceListener','BusChild','SDState','SDBus','SDHCIState','SSIBus','SSIPeripheral','PCIDevice',
 'RAMBlock','ptimer_state','QemuConsole','DisplayState','qemu_irq','MiBandStore','NetClientState','QEMUFile',
 'ARMISARegisters','CPUARMState','CPUArchState','TZMPC',
}

class Rec:
    def __init__(s, name): s.name=name; s.size=None; s.align=None; s.leaves=[]; s.opaque=[]; s.top=[]   # leaves: (off,bit,type,name,path)
    
def parse(path):
    recs = {}
    cur = None
    stack = []   # (depth, type_name, skip)
    for ln in open(path, errors='replace'):
        ln = ln.rstrip('\n')
        if HDR.match(ln):
            cur = None; stack = []; continue
        m = SIZEOF.match(ln)
        if m and cur is not None:
            cur.size = int(m.group(1)); cur.align = int(m.group(2)); continue
        m = FIELD.match(ln)
        if not m: continue
        off = int(m.group(1)); bit = None if m.group(2) is None else (int(m.group(2)), int(m.group(3)))
        depth = (len(m.group(4)) - 1) // 2
        txt = m.group(5)
        if cur is None:
            mm = re.match(r'(struct|union)\s+(\S+)$', txt)
            if not mm: continue
            cur = Rec(mm.group(2)); recs[cur.name] = cur; stack = []
            continue
        while stack and stack[-1][0] >= depth: stack.pop()
        skip = any(x[2] for x in stack)
        mm = re.match(r'(struct|union)\s+(\S+)\s+(\S+)$', txt)
        mm2 = re.match(r'(struct|union)\s+\(unnamed (struct|union) at [^)]*\)\s+(\S+)$', txt)
        mm3 = re.match(r'(struct|union)\s+\(unnamed (struct|union) at [^)]*\)$', txt)
        mm4 = re.match(r'(struct|union)\s+\(anonymous (struct|union) at [^)]*\)$', txt)
        # S5: a member whose type is an unnamed record of the enclosing record prints as "struct Outer::(unnamed at FILE:L:C) member"
        mm5 = re.match(r'(struct|union)\s+\S+::\((?:unnamed|anonymous)(?: (?:struct|union))? at [^)]*\)\s+(\S+)$', txt)
        if mm or mm2 or mm3 or mm4 or mm5:
            tname = mm.group(2) if mm else '(anon)'
            fname = (mm.group(3) if mm else (mm2.group(3) if mm2 else (mm5.group(2) if mm5 else '')))
            sk = tname in OPAQUE
            if not stack and fname and re.match(r'^[A-Za-z_][A-Za-z_0-9]*$', fname) and bit is None:
                cur.top.append((off, fname))     # S5: a direct member that is itself a record (layout guard)
            if sk: cur.opaque.append((off, tname, fname, '.'.join([x[1] for x in stack] + [fname])))
            stack.append((depth, fname, sk or skip))
            continue
        if skip: continue
        # leaf: "<type> <name>" - name is last token; type may contain spaces, '*', '[N]'
        mt = re.match(r'(.*?)\s*(\*?)\s*([A-Za-z_][A-Za-z_0-9]*)$', txt)
        # arrays print as "T[N] name"; pointers as "T * name"
        parts = txt.rsplit(' ', 1)
        if len(parts) != 2: continue
        typ, name = parts
        cur.leaves.append((off, bit, typ.strip(), name, '.'.join([x[1] for x in stack] + [name])))
    return recs
if __name__ == '__main__':
    r = parse(sys.argv[1])
    print(len(r), 'records')
    for n in sys.argv[2:]:
        print(n, r[n].size, len(r[n].leaves), 'leaves', len(r[n].opaque), 'opaque')
