#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Resolve merge conflicts in translations/*.yml during an upstream sync.

The catalogs are sorted key lists, so a conflict is two sides adding or
deleting neighbouring keys. Each conflicted block becomes the union of both
sides, sorted by key, less any key upstream deleted (present in the merge
base, absent from upstream's copy). Run from the repo root with the
conflicted files as arguments; each is rewritten in place.
"""
import re, subprocess, sys
def key(line):
    m = re.match(r'\s+("(?:[^"\\]|\\.)*"|\'(?:[^\']|\'\')*\'|[^:]+?):\s', line)
    if not m: return None
    k = m.group(1)
    if k[0] in '"\'': k = k[1:-1]
    return k
for path in sys.argv[1:]:
    base = subprocess.run(['git','show',f':1:{path}'],capture_output=True,text=True).stdout
    theirs = subprocess.run(['git','show',f':3:{path}'],capture_output=True,text=True).stdout
    bk = {key(l) for l in base.splitlines()}; tk = {key(l) for l in theirs.splitlines()}
    out=[]; state=None; ours=[]; th=[]
    for line in open(path).read().split('\n'):
        if line.startswith('<<<<<<< '): state='o'; ours=[]; th=[]; continue
        if state=='o' and line.startswith('======='): state='t'; continue
        if state=='t' and line.startswith('>>>>>>> '):
            keep=[l for l in ours if not (key(l) in bk and key(l) not in tk)]
            keep=[l for l in keep if key(l) not in {key(x) for x in th}]
            merged=sorted(keep+th,key=lambda l:(key(l) or ''))
            out.extend(merged); state=None; continue
        if state=='o': ours.append(line)
        elif state=='t': th.append(line)
        else: out.append(line)
    open(path,'w').write('\n'.join(out))
    print(path,'ok')
