#!/usr/bin/env python3
"""The translator's function discovery on a synthetic image (no game files): an
executable without relocations prelinked with a DLL that has them.

    test_discovery.py PATH_TO_SCIMITAR_RECOMP"""
import os
import re
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(__file__))
import test_prelink as P  # noqa: E402


def text():
    t = bytearray(b'\xcc' * 0x100)

    def put(rva, *parts):
        b = b''.join(p if isinstance(p, bytes) else struct.pack('<I', p) for p in parts)
        t[rva - 0x1000:rva - 0x1000 + len(b)] = b

    # The entry point: call [0x403000]; call 0x401030; jmp 0x401070
    put(0x1000, b'\xff\x15', 0x403000, b'\xe8', 0x1030 - 0x100b, b'\xe9', 0x1070 - 0x1010)
    # Two loader stubs back to back: push N; jmp [slot]. Only data points at them.
    put(0x1010, b'\x6a\x01\xff\x25', 0x403010)
    put(0x1018, b'\x6a\x02\xff\x25', 0x403014)
    # A function that fills its own jump table the first time:
    put(0x1030, b'\xbf', 0x404000, b'\x83\x3f\x00', b'\x74\x17')         # edi = table; if (!*edi) goto fill
    put(0x103a, b'\x8b\x4c\x24\x04', b'\xff\x24\x8d', 0x404000)            # jmp [ecx*4 + table]
    put(0x1045, b'\xb8', 1, b'\xc3', b'\xb8', 2, b'\xc3')                  # the two cases
    put(0x1051, b'\xb8', 0x401045, b'\x89\x07', b'\xb8', 0x40104b, b'\x89\x47\x04', b'\xeb\xce')
    # A two-level switch on esi = 1..3 whose check is on a copy, esi - 1, and
    # inside its first case another on esi, with no check of its own.
    put(0x1070, b'\x8d\x46\xff', b'\x83\xf8\x02', b'\x77\x1d')         # eax = esi - 1; if (eax > 2) goto ret
    put(0x1078, b'\x0f\xb6\x86', 0x40109f, b'\xff\x24\x85', 0x401098)  # jmp [bytes[esi]*4 + words]
    put(0x1086, b'\x0f\xb6\x8e', 0x4010ab, b'\xff\x24\x8d', 0x4010a4)
    put(0x1094, b'\xc3\xc3\xc3\xc3')
    put(0x1098, 0x401086, 0x401094, b'\x00\x01\x00')                  # each byte table follows its words
    put(0x10a4, 0x401096, 0x401097, b'\x01\x00\x01')
    return bytes(t)


def main():
    dll, _ = P.pe(0x20000000, True, 0x1010,
                  [('.text', 0x1000, b'\xa1\x00\x20\x00\x20\xc3' + bytes(10) + b'\xb0\x01\xc2\x0c\x00', P.CODE),
                   ('.data', 0x2000, struct.pack('<I', 0x1234), P.DATA)],
                  exports={'f': 0x1000}, relocs=[0x1001])
    # The second stub's address is alone between words that are not code.
    data = struct.pack('<4I', 0x401018, 0x12345678, 0x401010, 0x12345678).ljust(0x1010, b'\0')
    exe, _ = P.pe(0x400000, False, 0x1000, [('.text', 0x1000, text(), P.CODE), ('.data', 0x3000, data, P.DATA)],
                  imports=[('a.dll', ['f']), ('KERNEL32.dll', ['ExitProcess'])])
    with tempfile.TemporaryDirectory() as d:
        paths = [os.path.join(d, 'game.exe'), os.path.join(d, 'a.dll')]
        for path, b in zip(paths, [exe, dll]):
            open(path, 'wb').write(b)
        merged = os.path.join(d, 'merged.exe')
        P.L.link(paths, merged, None)
        r = subprocess.run([sys.argv[1], '--image', merged, '--all', '--parts', '1', '--weak-imports',
                            '--out', os.path.join(d, 'out.cpp')], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        src = ''.join(open(os.path.join(d, f)).read() for f in sorted(os.listdir(d)) if f.endswith('.cpp'))
        found = set(re.findall(r'^void f_([0-9a-f]{8})\(', src, re.M))
        for a in ('00401000', '00401010', '00401018', '00401030'):
            assert a in found, (a, found)
        # The cases are labels of their function, not functions.
        for a in ('00401045', '0040104b', '00401086', '00401094', '00401096', '00401097'):
            assert a not in found and f'case 0x{a}u: goto L_{a}' in src, a
    print('discovery: ok')


if __name__ == '__main__':
    main()
