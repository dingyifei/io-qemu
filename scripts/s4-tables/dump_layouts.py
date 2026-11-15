#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Dump clang record layouts for hw/arm TUs of a build. usage: dump_layouts.py <build dir> <outdir> <file.c>...  env SRC = source tree (default: parent of the build dir)
# S5 (D4): the home-directory prefix is written as ~ in the layout files (clang prints the absolute source path of anonymous records).
import json, subprocess, sys, os, shlex
build, out = sys.argv[1], sys.argv[2]
SRC = os.path.abspath(os.environ.get('SRC') or os.path.join(build, '..'))
HOME = os.path.expanduser('~')
os.makedirs(out, exist_ok=True)
cc = json.load(open(os.path.join(build, 'compile_commands.json')))
by = {}
for e in cc:
    by[e['file'].split('/')[-1] if '/hw/arm/' in e['file'] or e['file'].startswith('../hw/arm/') else e['file']] = e
for f in sys.argv[3:]:
    e = [x for x in cc if x['file'].endswith('hw/arm/' + f)][0]
    cmd = e['command'].split(' -MD ')[0] + ' -Xclang -fdump-record-layouts-complete -w -o /dev/null -c ' + SRC + '/hw/arm/' + f
    r = subprocess.run(cmd, shell=True, cwd=build, capture_output=True, text=True)
    open(os.path.join(out, f + '.layout'), 'w').write(r.stdout.replace(HOME, '~'))
    print(f, len(r.stdout.splitlines()), r.returncode, r.stderr[:200].replace(HOME, '~'))
