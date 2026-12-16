#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pulls named function definitions, verbatim, out of r8152.c:
    extract.py r8152.c funcs.txt out.c"""
import re, sys
SRC = open(sys.argv[1]).read().split('\n')

def find_def(name):
    # a definition: name( at line start or after return type, not ending in ';'
    pat = re.compile(r'^(?:static\s+)?(?:inline\s+)?[\w\s\*]*\b' + re.escape(name) + r'\s*\(')
    for i, line in enumerate(SRC):
        if line.startswith((' ', '\t', '#', '/', '}')):
            continue
        cand = line
        start = i
        # return type may be on previous line ("static\nint foo(")
        if re.match(r'^' + re.escape(name) + r'\s*\(', line) and i > 0 and SRC[i-1].strip() and not SRC[i-1].rstrip().endswith((';', '}', '*/')):
            start = i - 1
        if not pat.match(line) and not re.match(r'^' + re.escape(name) + r'\s*\(', line):
            continue
        # scan to the opening brace / semicolon
        j = i
        while j < len(SRC) and '{' not in SRC[j] and not SRC[j].rstrip().endswith(';'):
            j += 1
        if j >= len(SRC) or SRC[j].rstrip().endswith(';') and '{' not in SRC[j]:
            continue   # a prototype
        depth = 0
        k = j
        while True:
            depth += SRC[k].count('{') - SRC[k].count('}')
            if depth == 0 and '}' in SRC[k]:
                break
            k += 1
        return start, k
    return None

names = [n.strip() for n in open(sys.argv[2]).read().split() if n.strip() and not n.startswith('#')]
out, missing = [], []
spans = []
for n in names:
    r = find_def(n)
    if r is None:
        missing.append(n)
        continue
    spans.append((r[0], r[1], n))
spans.sort()
for s, e, n in spans:
    out.append(f'/* r8152.c lines {s+1}-{e+1} */')
    out.extend(SRC[s:e+1])
    out.append('')
open(sys.argv[3], 'w').write('\n'.join(out) + '\n')
if missing:
    print('MISSING:', ' '.join(missing), file=sys.stderr)
