#!/usr/bin/env python3
"""tools/prelink.py on two synthetic modules (no game files): an executable
importing a function from a DLL that must move, and both importing from a
system DLL."""
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import prelink as L  # noqa: E402

CODE = 0x60000020 | L.SCN_EXEC
RDATA = 0x40000040
DATA = 0xc0000040


def pe(base, is_dll, entry, sections, imports=(), exports=None, relocs=()):
    """A PE32 file. sections: [(name, rva, bytes, flags)]; imports and the
    export table are written into a section of their own at 0x8000."""
    idata = bytearray()
    rva0 = 0x8000

    def put(b):
        idata.extend(b)
        while len(idata) % 4:
            idata.append(0)
        return rva0 + len(idata) - len(b) - (-len(b) % 4)

    descs = []
    iat_slots = {}
    for dll, names in imports:
        hn = [put(b'\0\0' + n.encode() + b'\0') for n in names]
        ilt = put(struct.pack(f'<{len(hn) + 1}I', *hn, 0))
        iat = put(struct.pack(f'<{len(hn) + 1}I', *hn, 0))
        for k, n in enumerate(names):
            iat_slots[(dll, n)] = iat + 4 * k
        descs.append((ilt, put(dll.encode() + b'\0'), iat))
    imp = put(b''.join(struct.pack('<IIIII', i, 0, 0, n, a) for i, n, a in descs) + bytes(20))
    exp = 0
    if exports:
        names = sorted(exports)
        nrvas = [put(n.encode() + b'\0') for n in names]
        f = put(struct.pack(f'<{len(names)}I', *[exports[n] for n in names]))
        nm = put(struct.pack(f'<{len(names)}I', *nrvas))
        o = put(struct.pack(f'<{len(names)}H', *range(len(names))))
        exp = put(struct.pack('<IIHHIIIIIII', 0, 0, 0, 0, nrvas[0], 1, len(names), len(names), f, nm, o))
    rel = bytearray()
    for r in relocs:
        rel += struct.pack('<IIHH', r & ~0xfff, 12, 0x3000 | (r & 0xfff), 0)
    rel_rva = put(bytes(rel)) if rel else 0
    secs = list(sections) + [('.idata', rva0, bytes(idata), RDATA)]
    out = bytearray(0x400)
    out[0:2] = b'MZ'
    struct.pack_into('<I', out, 0x3c, 0x40)
    out[0x40:0x44] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', out, 0x44, 0x14c, len(secs), 0, 0, 0, 224, 0x2102 if is_dll else 0x0102)
    o = 0x58
    struct.pack_into('<HBBIIIIII', out, o, 0x10b, 2 if is_dll else 10, 0, 0, 0, 0, entry, 0x1000, 0)
    struct.pack_into('<IIIHHHHHHIIIIHHIIIIII', out, o + 28, base, 0x1000, 0x200, 5, 1, 0, 0, 5, 1, 0,
                     0x10000, 0x400, 0, 2, 0, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    dirs = {0: (exp, 40 if exp else 0), 1: (imp, 20 * (len(descs) + 1)), 5: (rel_rva, len(rel))}
    for k, (r, s) in dirs.items():
        struct.pack_into('<II', out, o + 96 + 8 * k, r, s)
    p = o + 224
    for name, rva, data, fl in secs:
        raw = len(out)
        out[p:p + 8] = name.encode().ljust(8, b'\0')
        struct.pack_into('<IIIIIIHHI', out, p + 8, max(len(data), 1), rva, len(data), raw, 0, 0, 0, 0, fl)
        out += data
        while len(out) % 0x200:
            out.append(0)
        p += 40
    return bytes(out), iat_slots


def main():
    L.DLL_BASE = 0x00800000
    # a.dll wants 0x20000000; its code reads its own data word (relocated).
    dll, _ = pe(0x20000000, True, 0x1010,
                [('.text', 0x1000, b'\xa1\x00\x20\x00\x20\xc3' + bytes(10) + b'\xb0\x01\xc2\x0c\x00', CODE),
                 ('.data', 0x2000, struct.pack('<I', 0x1234), DATA)],
                imports=[('KERNEL32.dll', ['Sleep'])], exports={'f': 0x1000, 'g': 0x1005}, relocs=[0x1001])
    exe, slots = pe(0x400000, False, 0x1000, [('.text', 0x1000, b'\xff\x15\x00\x00\x00\x00\xc3', CODE)],
                    imports=[('a.dll', ['f']), ('KERNEL32.dll', ['ExitProcess'])])
    with tempfile.TemporaryDirectory() as d:
        paths = [os.path.join(d, 'game.exe'), os.path.join(d, 'a.dll')]
        for path, data in zip(paths, [exe, dll]):
            open(path, 'wb').write(data)
        out, table = os.path.join(d, 'merged.exe'), os.path.join(d, 'modules.inc')
        L.link(paths, out, table)
        m = L.Module(out)
        mem = lambda va: L.u32(m.mem, va - m.base)  # noqa: E731
        # The executable's slot for a!f holds the DLL's moved address.
        assert mem(0x400000 + slots[('a.dll', 'f')]) == 0x00801000, hex(mem(0x400000 + slots[('a.dll', 'f')]))
        # The DLL's relocated read points at its moved data.
        assert mem(0x00801001) == 0x00802000
        assert mem(0x00802000) == 0x1234
        # Trailing zeros are left out of the file, but never part of a word:
        # the translator reads pointers from it.
        raw = open(out, 'rb').read()
        hdr = L.u32(raw, 0x3c)
        first = hdr + 24 + L.u16(raw, hdr + 20)
        for k in range(L.u16(raw, hdr + 6)):
            va, size = L.u32(raw, first + 40 * k + 12), L.u32(raw, first + 40 * k + 16)
            if va == 0x00802000 - 0x400000:
                assert size == 4, size
                break
        else:
            raise AssertionError('no section for a.dll data')
        assert L.ident('stronghold crusader') == 'stronghold_crusader'
        # Only the system DLL's imports remain, from both modules.
        imps = sorted((L.base_name(dll), [n for _, n in e]) for dll, e in m.imports)
        assert imps == [('kernel32', ['ExitProcess']), ('kernel32', ['Sleep'])], imps
        # The DLL's entry point and the exports other modules import are listed
        # for the translator: a.dll is linked by GNU ld (linker version 2, as
        # MinGW's DLLs, whose exported data is in .text), so not g, which
        # nothing imports.
        assert m.exports == {'a!f': 0x00801000 - 0x400000, 'a!DllMain': 0x00801010 - 0x400000}, m.exports
        # The relocation sites, rebased (discovery reads them).
        assert 0x00801001 - 0x400000 in m.relocs
        # The DLL's header records its new base (the C runtime reads it).
        assert L.Module(out).base == 0x400000
        pe_off = L.u32(m.mem, 0x00800000 - 0x400000 + 0x3c)
        assert L.u32(m.mem, 0x00800000 - 0x400000 + pe_off + 52) == 0x00800000
        t = open(table).read()
        assert '{"a", "a.dll", 0x00800000u' in t and '{"f", 0x00801000u}' in t, t
        assert '{"g", 0x00801005u}' in t and 'd_game[] = {"a", nullptr}' in t, t
        # The DLL's imports from a missing guest DLL would stay system imports;
        # an export a module lacks is an error.
        bad, _ = pe(0x400000, False, 0x1000, [('.text', 0x1000, b'\xc3', CODE)], imports=[('a.dll', ['h'])])
        open(paths[0], 'wb').write(bad)
        try:
            L.link(paths, out, None)
            raise AssertionError('missing export accepted')
        except L.LinkError as e:
            assert 'exports no h' in str(e)
    print('prelink: ok')


if __name__ == '__main__':
    main()
