#!/usr/bin/env python3
"""Nearest-symbol lookup for a Mach-O x86_64 binary: macho-sym.py <file> <hexaddr>..."""
import struct, sys

def syms(path):
    d = open(path, 'rb').read()
    magic, = struct.unpack_from('<I', d, 0)
    if magic not in (0xfeedfacf, 0xfeedface):
        raise SystemExit('%s: not a Mach-O' % path)
    ncmds, = struct.unpack_from('<I', d, 16)
    off = 32
    out = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', d, off)
        if cmd == 0x2:                       # LC_SYMTAB
            symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', d, off + 8)
            for i in range(nsyms):
                strx, ntype, nsect, ndesc, value = struct.unpack_from('<IBBHQ', d, symoff + i * 16)
                if value == 0:
                    continue
                e = d.index(b'\0', stroff + strx)
                out.append((value, d[stroff + strx:e].decode('utf-8', 'replace')))
        off += cmdsize
    out.sort()
    return out

s = syms(sys.argv[1])
for arg in sys.argv[2:]:
    a = int(arg, 16)
    lo = None
    for v, n in s:
        if v <= a:
            lo = (v, n)
        else:
            break
    print('%#x -> %s + %#x' % (a, lo[1] if lo else '?', a - lo[0] if lo else 0))
