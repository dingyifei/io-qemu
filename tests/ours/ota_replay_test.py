#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay of a flash summary against the virtual phone's sender (hw/arm/ours_ota_core.h), no emulator.

usage: ota_replay_test.py <ota_test binary> [<flash summary json>]
The summary is not part of this tree: it is a step list of business-9 messages that you wrote down yourself from a flash you
were entitled to observe. Without it the test is skipped (exit 0). Format: {"steps": [{"d": "tx"|"rx", "type": n, "json": {...}
or null}, ...], "totalSlices": n, "totalSliceBytes": n}, the messages in order up to the glasses' type 9, where each file's slices
are one step {"d": "tx", "type": 7, "name", "bytes", "slices", "first", "last"} (no rx 7 steps); no payload bytes. This test builds a synthetic package with the summary's file names and sizes (random bytes, a manifest with their
MD5s), lets the stub glasses of ota_test pull it in the summary's file order, and checks that the sender's messages match the
summary: the opening queries and their JSON, the type 5 and type 6 replies, and for every file the slice count, first and last
slice size; then the totals. Exit 0 = pass or skipped."""
import hashlib, json, os, random, subprocess, sys, tempfile


def main():
    if len(sys.argv) < 3 or not sys.argv[2]:
        print('ota replay: skipped (no flash summary given)')
        return 0
    binary, rec_path = sys.argv[1], sys.argv[2]
    rec = json.load(open(rec_path))
    steps = rec['steps']
    fails = []
    # what the summary says the phone sent before the glasses took over: the queries (tx types up to the type 4 start)
    queries, qjson = [], {}
    for s in steps:
        if s['d'] == 'tx' and s['type'] in (1, 2, 3, 4, 11):
            queries.append(s['type'])
            if s.get('json') is not None:
                qjson.setdefault(s['type'], s['json'])
            if s['type'] == 4:
                break
    otasize = qjson.get(3, {}).get('OtaSize', 0)
    version = next(s['json']['OtaVersion'] for s in steps if s['d'] == 'tx' and s['type'] == 5)
    files = [s for s in steps if s['d'] == 'tx' and s['type'] == 7]
    with tempfile.TemporaryDirectory() as d:
        rnd = random.Random(12345)
        man = []
        for f in files:
            data = bytes(rnd.getrandbits(8) for _ in range(f['bytes'])) if f['bytes'] < 200000 else os.urandom(f['bytes'])
            open(os.path.join(d, f['name']), 'wb').write(data)
            man.append({'Name': f['name'], 'Size': f['bytes'], 'Md5': hashlib.md5(data).hexdigest(), 'Kind': 1, 'Where': '0', 'Path': ''})
        open(os.path.join(d, 'OtaFileInfo.json'), 'w').write(json.dumps(man, indent=4))
        r = subprocess.run([binary, 'replay', d, ','.join(map(str, queries)), str(otasize), version], capture_output=True, text=True)
    out = r.stdout.splitlines()
    if r.returncode:
        fails.append('ota_test replay exit %d: %s' % (r.returncode, ' | '.join(l for l in out if 'FAIL' in l)[:400]))
    # 1. message order up to the install announcement and the first query after it
    want = []
    for s in steps:
        want.append('%s %d' % (s['d'], s['type']))
        if s['d'] == 'rx' and s['type'] == 9:
            break
    want.append('tx 1')
    got = [' '.join(l.split()[:2]) for l in out if l.startswith(('tx ', 'rx '))]
    if got != want:
        fails.append('order differs:\n  want %s\n  got  %s' % (want, got))
    # 2. JSON of the phone's queries and replies
    for l in out:
        p = l.split(' ', 2)
        if p[0] == 'tx' and len(p) == 3 and p[1] in ('3', '4', '5'):
            if json.loads(p[2]) != (qjson.get(int(p[1])) if p[1] != '5' else {'OtaVersion': version}):
                fails.append('tx %s JSON %s differs from the summary' % (p[1], p[2]))
    # 3. per file: slices, first and last
    by = {l.split('name=')[1].split()[0]: dict(kv.split('=') for kv in l.split()[2:]) for l in out if l.startswith('tx 7 ')}
    for f in files:
        g = by.get(f['name'])
        if not g or (int(g['bytes']), int(g['slices']), int(g['first']), int(g['last'])) != (f['bytes'], f['slices'], f['first'], f['last']):
            fails.append('file %s: summary %s, sender %s' % (f['name'], (f['bytes'], f['slices'], f['first'], f['last']), g))
    # 4. totals
    tot = [l for l in out if l.startswith('served ')]
    want_tot = 'served bytes=%d slices=%d' % (rec['totalSliceBytes'], rec['totalSlices'])
    if tot != [want_tot]:
        fails.append('totals: want %s, got %s' % (want_tot, tot))
    for f in fails:
        print('FAIL', f)
    print('ota replay of %s: %d files, %d slices, %d bytes: %d failed' % (os.path.basename(rec_path), len(files), rec['totalSlices'], rec['totalSliceBytes'], len(fails)))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
