#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""symbolicate.py -- turn CRASH.TXT into function names using the game's linker map.

    python symbolicate.py CRASH.TXT game.map

WHY. The catcher prints offsets from the start of the game's text (epc-base,
ra-base, CHAIN, GAME) -- in exactly the numbers in which the map describes the
functions. By hand this is a grep through the map: you find the nearest symbol
NOT GREATER than the address. Five addresses -- five minutes; over a week of
hunting that is hours, and every time there is a chance to pick the wrong
line. The script does the same and does not get tired.

WHAT IT READS FROM THE MAP. Lines like

    .text.foo      0x0000000000123456       0x40 src/foo.o
                   0x0000000000123456                foo

that is, the address and the name of a symbol. Take them all, sort them, and
for every address looked up -- the nearest one below plus the offset inside
the function.

THE LIMIT OF TRUST. If an address lies past the last symbol or before the
first one, the script says so ("outside the map") instead of inventing a
name: lying here costs more than staying silent -- with a false name people
search where the crash did not happen.

BUILD NUMBER CHECK. If the report has a `build` line and a build.h lies next
to the map, the script compares the numbers and warns on a mismatch: a map
from another build gives plausible but wrong names -- the worst kind of lie.
"""
import io
import os
import re
import sys

HEX = r'0x([0-9a-fA-F]+)'


def load_map(path):
    """Symbol addresses and names from the linker map. Returns a sorted list."""
    syms = []
    text_base = None
    pat_sym = re.compile(r'^\s+0x0*([0-9a-fA-F]{8,16})\s+(\S+)\s*$')
    pat_text = re.compile(r'^\.text\s+0x0*([0-9a-fA-F]{8,16})')
    for line in io.open(path, encoding='utf-8', errors='replace'):
        m = pat_text.match(line)
        if m and text_base is None:
            text_base = int(m.group(1), 16)
        m = pat_sym.match(line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        name = m.group(2)
        # Map noise: fill entries, sections, numbers
        if name.startswith('.') or name.startswith('0x') or '=' in name:
            continue
        syms.append((addr, name))
    syms.sort()
    return syms, text_base


def resolve(syms, text_base, off):
    """Offset from the start of text -> 'name+0xNN' or None."""
    if not syms:
        return None
    addr = off + (text_base or 0)
    lo, hi = 0, len(syms) - 1
    if addr < syms[0][0] or addr > syms[-1][0] + 0x10000:
        return None
    best = None
    while lo <= hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= addr:
            best = mid
            lo = mid + 1
        else:
            hi = mid - 1
    if best is None:
        return None
    base, name = syms[best]
    delta = addr - base
    return '%s+0x%X' % (name, delta) if delta else name


def build_of_map(map_path):
    """Build number from the build.h next to the map -- to check it against the report."""
    d = os.path.dirname(os.path.abspath(map_path))
    for cand in (os.path.join(d, 'src', 'build.h'), os.path.join(d, 'build.h')):
        if not os.path.exists(cand):
            continue
        for line in io.open(cand, encoding='utf-8', errors='replace'):
            m = re.match(r'#define\s+(?:SDBG_BUILD_NUMBER|BUILD_NUMBER|PSRC_BUILD_NUMBER)\s+(\d+)', line.strip())
            if m:
                return int(m.group(1))
    return None


def main(argv):
    if len(argv) < 3:
        sys.stderr.write(__doc__)
        return 2
    crash_path, map_path = argv[1], argv[2]
    syms, text_base = load_map(map_path)
    if not syms:
        sys.stderr.write('not a single symbol found in the map %s\n' % map_path)
        return 1
    sys.stdout.write('map: %s, %d symbols, text base 0x%08X\n'
                     % (map_path, len(syms), text_base or 0))

    report = io.open(crash_path, encoding='utf-8', errors='replace').read()

    # A PRX linked at zero contains module-relative addresses in its map.
    # An absolute map uses runtime addresses, with .text potentially starting
    # after the start of the module. For that case use the reported base.
    m = re.search(r'^textbase\s+([0-9A-Fa-f]{8})', report, re.M)
    if text_base is not None and text_base < 0x08000000:
        text_base = 0
    elif m:
        text_base = int(m.group(1), 16)

    # Build check: report `build    000001CB`
    m = re.search(r'^build\s+([0-9A-Fa-f]{8})', report, re.M)
    if m:
        rb = int(m.group(1), 16)
        mb = build_of_map(map_path)
        sys.stdout.write('report build: %d\n' % rb)
        if mb is not None and mb != rb:
            sys.stdout.write('WARNING: the map was built for %d, the report is from %d -- '
                             'names will be plausible and WRONG\n' % (mb, rb))
    sys.stdout.write('\n')

    out = []

    def line(label, off):
        name = resolve(syms, text_base, off)
        out.append('%-9s 0x%08X  %s' % (label, off, name or '(outside the map)'))

    for label in ('epc-base', 'ra-base'):
        m = re.search(r'^%s\s+([0-9A-Fa-f]{8})' % re.escape(label), report, re.M)
        if m:
            line(label, int(m.group(1), 16))

    m = re.search(r'^CHAIN:(.*)$', report, re.M)
    if m:
        pairs = re.findall(r'([0-9A-Fa-f]{8})<([0-9A-Fa-f]{8})', m.group(1))
        if pairs:
            out.append('')
            out.append('catcher call chain (callee <- call site):')
            for func, call in pairs:
                f = resolve(syms, text_base, int(func, 16)) or '(outside the map)'
                c = resolve(syms, text_base, int(call, 16)) or '(outside the map)'
                out.append('  %-40s <- %s' % (f, c))

    # ---- THE CHAIN FROM THE GAME'S STACK. Lines like
    #   0BABF59C 001A36AC<001B09BC
    # that is, the address of the stack word, the called function and the call site.
    # PRINTED IN REVERSE ORDER -- from main down to the crash site: on MIPS the
    # stack grows down, the file goes bottom-up, and a human reads it more
    # easily the way any backtrace is read -- from the root to the leaf.
    stack_pairs = re.findall(r'^([0-9A-Fa-f]{8})\s+([0-9A-Fa-f]{8})<([0-9A-Fa-f]{8})\s*$',
                             report, re.M)
    if stack_pairs:
        out.append('')
        out.append('chain from the game stack, from main to the crash site '
                   '(some lines below sp are leftovers of earlier calls):')
        for slot, func, call in reversed(stack_pairs):
            f = resolve(syms, text_base, int(func, 16)) or '(outside the map)'
            c = resolve(syms, text_base, int(call, 16)) or '(outside the map)'
            out.append('  [%s] %-40s <- %s' % (slot, f, c))

    m = re.search(r'^GAME:(.*)$', report, re.M)
    if m:
        addrs = re.findall(r'[AS]([0-9A-Fa-f]{8})', m.group(1))
        if addrs:
            out.append('')
            out.append('stack window (less reliable -- no jal check):')
            for a in addrs:
                name = resolve(syms, text_base, int(a, 16))
                out.append('  0x%08X  %s' % (int(a, 16), name or '(outside the map)'))

    if not out:
        sys.stdout.write('not a single address found in the report '
                         '(expected lines epc-base / ra-base / CHAIN / GAME)\n')
        return 1
    sys.stdout.write('\n'.join(out) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
