#!/usr/bin/env python3
"""Prelinks an executable and its DLLs into one PE32 image.

The translator (scimitar-recomp) and its Windows loader work on one image at
fixed addresses. Stronghold Crusader is an executable plus the Miles
sound DLL. This tool does at build time what the
Windows loader does at run time:

- places the executable at its own base and every DLL at a base of its own
  from 0x03000000 up, applying each DLL's base relocations;
- binds imports between the game's modules: their import address table slots
  get the exported address, so `call [slot]` becomes an ordinary indirect call;
- keeps the imports from system DLLs (KERNEL32, d3d9...) in one import
  directory, for the platform layer to provide;
- lists every module's exported code and entry point in one export directory,
  so the translator finds them;
- writes the modules' base relocations into one relocation directory, which the
  translator's function discovery reads.

The merged image's section table does not fit the executable's 4 KB header
page; the translator reads it from the file, and the port restores the
executable's own header page in guest memory after loading (main.cpp).

It also writes a C++ table of the modules (name, base, size, entry point,
exports) for the port's LoadLibrary, GetModuleHandle and GetProcAddress.

    prelink.py --out merged.exe --table modules.inc EXE DLL...
"""
import argparse
import os
import struct
import sys

# Above the executable, below the guest heap of scimitar-recomp's compact
# layout (0x08000000): the game's modules and its heap stay in the low 2 GB, as
# 32-bit Windows code expects (D3DX rejects pointers with the top bit set).
DLL_BASE = 0x03000000
HEAP_BASE = 0x08000000
ALIGN = 0x10000

SCN_CODE = 0x00000020
SCN_EXEC = 0x20000000
SCN_READ = 0x40000000
SCN_WRITE = 0x80000000


class LinkError(Exception):
    pass


def u16(d, o):
    return struct.unpack_from('<H', d, o)[0]


def u32(d, o):
    return struct.unpack_from('<I', d, o)[0]


def base_name(path):
    """Lower-case file name without extension: 'MSVCR100.dll' -> 'msvcr100'."""
    n = os.path.basename(path).lower()
    return n.rsplit('.', 1)[0] if '.' in n else n


class Module:
    def __init__(self, path, data=None):
        self.path = path
        self.name = base_name(path)
        self.file = os.path.basename(path)
        d = data if data is not None else open(path, 'rb').read()
        if d[:2] != b'MZ':
            raise LinkError(f'{path}: not a PE file')
        pe = u32(d, 0x3c)
        if d[pe:pe + 4] != b'PE\0\0' or u16(d, pe + 4) != 0x14c:
            raise LinkError(f'{path}: not a PE32 i386 file')
        nsec, optsize = u16(d, pe + 6), u16(d, pe + 20)
        self.is_dll = bool(u16(d, pe + 22) & 0x2000)
        opt = pe + 24
        if u16(d, opt) != 0x10b:
            raise LinkError(f'{path}: not PE32')
        self.entry_rva = u32(d, opt + 16)
        self.linker = d[opt + 2]  # major linker version: GNU ld writes 2, MSVC 6 and later
        self.pref_base = u32(d, opt + 28)
        self.size = u32(d, opt + 56)
        self.header_size = u32(d, opt + 60)
        ndirs = u32(d, opt + 92)
        self.dirs = [struct.unpack_from('<II', d, opt + 96 + 8 * k) if k < ndirs else (0, 0)
                     for k in range(16)]
        self.sections = []  # (name, rva, vsize, flags)
        self.mem = bytearray(self.size)
        self.mem[:self.header_size] = d[:self.header_size]
        for k in range(nsec):
            s = opt + optsize + 40 * k
            name = d[s:s + 8].rstrip(b'\0').decode('latin-1')
            vsize, rva, rawsize, rawoff = struct.unpack_from('<IIII', d, s + 8)
            flags = u32(d, s + 36)
            vsize = vsize or rawsize
            n = min(rawsize, vsize)
            self.mem[rva:rva + n] = d[rawoff:rawoff + n]
            self.sections.append((name, rva, vsize, flags))
        self.base = self.pref_base
        self.relocs = self._relocs()
        self.exports, self.ordinals, self.forwards = self._exports()
        self.imports = self._imports()
        if self.dirs[9][0] and self.is_dll:
            raise LinkError(f'{path}: a DLL with static TLS is not supported')

    def _cstr(self, rva):
        e = self.mem.index(b'\0', rva)
        return self.mem[rva:e].decode('latin-1')

    def _relocs(self):
        rva, size = self.dirs[5]
        out, p = [], rva
        while p + 8 <= rva + size:
            page, block = u32(self.mem, p), u32(self.mem, p + 4)
            if block < 8:
                break
            for k in range((block - 8) // 2):
                e = u16(self.mem, p + 8 + 2 * k)
                if e >> 12 == 3:
                    out.append(page + (e & 0xfff))
                elif e >> 12 != 0:
                    raise LinkError(f'{self.path}: relocation type {e >> 12}')
            p += block
        return out

    def _exports(self):
        """name -> rva, ordinal -> rva, and forwarders name/ordinal -> 'dll.fn'."""
        rva, size = self.dirs[0]
        names, ords, fwd = {}, {}, {}
        if not rva:
            return names, ords, fwd
        m = self.mem
        ord_base, nfuncs, nnames = u32(m, rva + 16), u32(m, rva + 20), u32(m, rva + 24)
        funcs, namep, ordp = u32(m, rva + 28), u32(m, rva + 32), u32(m, rva + 36)
        for k in range(nfuncs):
            f = u32(m, funcs + 4 * k)
            if not f:
                continue
            if rva <= f < rva + size:
                fwd[ord_base + k] = self._cstr(f)
            else:
                ords[ord_base + k] = f
        for k in range(nnames):
            n = self._cstr(u32(m, namep + 4 * k))
            o = ord_base + u16(m, ordp + 2 * k)
            if o in fwd:
                fwd[n] = fwd[o]
            elif o in ords:
                names[n] = ords[o]
        return names, ords, fwd

    def _imports(self):
        """[(dll, [(iat_rva, name or ordinal int)])]"""
        rva, _ = self.dirs[1]
        out = []
        m = self.mem
        p = rva
        while rva:
            ilt, name, iat = u32(m, p), u32(m, p + 12), u32(m, p + 16)
            if not name:
                break
            entries = []
            k = 0
            while True:
                e = u32(m, (ilt or iat) + 4 * k)
                if not e:
                    break
                entries.append((iat + 4 * k, e & 0xffff if e & 0x80000000 else self._cstr(e + 2)))
                k += 1
            out.append((self._cstr(name), entries))
            p += 20
        return out

    def is_code(self, rva):
        return any(rva >= r and rva < r + vs and fl & SCN_EXEC for _, r, vs, fl in self.sections)

    def rebase(self, new_base):
        delta = (new_base - self.pref_base) & 0xffffffff
        if delta and not self.relocs and any(fl & SCN_EXEC for *_, fl in self.sections):
            raise LinkError(f'{self.path}: must move but has no relocations')
        for r in self.relocs:
            v = u32(self.mem, r)
            struct.pack_into('<I', self.mem, r, (v + delta) & 0xffffffff)
        # The header's ImageBase, which the C runtime reads (__ImageBase checks).
        pe = u32(self.mem, 0x3c)
        struct.pack_into('<I', self.mem, pe + 24 + 28, new_base)
        self.base = new_base


def resolve(mods, dll, sym, seen=(), zero=None):
    """Address of `sym` (name or ordinal) in the guest module `dll`, or None if
    it is a system DLL's; forwarders are followed. `zero` maps the names of
    data imports no module exports to a zeroed word."""
    m = mods.get(base_name(dll))
    if m is None:
        return None
    if isinstance(sym, int):
        if sym in m.ordinals:
            return m.base + m.ordinals[sym]
    elif sym in m.exports:
        return m.base + m.exports[sym]
    f = m.forwards.get(sym)
    if f is None and zero and sym in zero:
        return zero[sym]
    if f is None:
        raise LinkError(f'{m.name} exports no {sym}')
    if (m.name, sym) in seen:
        raise LinkError(f'forwarder loop at {m.name}!{sym}')
    tdll, tsym = f.split('.', 1)
    if tsym.startswith('#'):
        tsym = int(tsym[1:])
    r = resolve(mods, tdll, tsym, seen + ((m.name, sym),))
    if r is None:
        raise LinkError(f'{m.name}!{sym} forwards to the system DLL {f}')
    return r


def static_order(mods, exe):
    """The modules the executable loads through imports, dependencies first."""
    order, state = [], {}

    def visit(m):
        if state.get(m.name) == 2:
            return
        if state.get(m.name) == 1:
            return  # a cycle: the Windows loader breaks it the same way
        state[m.name] = 1
        for dll, _ in m.imports:
            d = mods.get(base_name(dll))
            if d is not None:
                visit(d)
        state[m.name] = 2
        order.append(m)

    visit(exe)
    return order


def link(paths, out_path, table_path, datas=None, aliases=(), zero_syms=()):
    mods_list = [Module(p, (datas or {}).get(p)) for p in paths]
    exe = mods_list[0]
    if exe.is_dll:
        raise LinkError('the first module must be the executable')
    mods = {}
    for m in mods_list:
        if m.name in mods:
            raise LinkError(f'two modules named {m.name}')
        mods[m.name] = m
    # Imports of one DLL served by another ("msvcrt=msvcr100").
    for a in aliases:
        frm, to = a.split('=')
        if to not in mods:
            raise LinkError(f'alias {a}: no module {to}')
        mods[frm] = mods[to]

    # Bases: the executable stays; DLLs packed from DLL_BASE.
    exe.rebase(exe.pref_base)
    nxt = max(DLL_BASE, (exe.base + exe.size + ALIGN - 1) & ~(ALIGN - 1))
    for m in mods_list[1:]:
        m.rebase(nxt)
        nxt = (nxt + m.size + ALIGN - 1) & ~(ALIGN - 1)
    end = nxt
    # The new section starts with zeroed words for --zero data imports.
    sec_va = end
    zero = {n: sec_va + 4 * k for k, n in enumerate(zero_syms)}

    # Imports: bind guest ones, collect system ones.
    system = []  # (dll, [(slot va, sym)])
    bound = set()  # addresses guest imports were bound to
    imported = set()  # names of modules another module imports
    for m in mods_list:
        m.deps = []
        for dll, entries in m.imports:
            if base_name(dll) in mods:
                d = mods[base_name(dll)].name
                imported.add(d)
                if d not in m.deps:
                    m.deps.append(d)
                for slot, sym in entries:
                    va = resolve(mods, dll, sym, zero=zero)
                    bound.add(va)
                    struct.pack_into('<I', m.mem, slot, va)
            else:
                system.append((dll, [(m.base + slot, sym) for slot, sym in entries]))

    # Exports and entry points (the translator's strong function starts).
    # DLLs linked by GNU ld (FreeType, built with MinGW) keep their read-only
    # data, exported tables included, in .text, and data taken for a function
    # start spreads false starts. Such a DLL, when other modules import it,
    # lists only the exports they import; any other DLL all its exported code.
    exports = []  # (name, va)
    for m in mods_list:
        if m.entry_rva and m is not exe:
            exports.append((f'{m.name}!DllMain', m.base + m.entry_rva))
        mixed = m.linker < 5
        wanted = lambda r: m.is_code(r) and (not mixed or m.name not in imported or m.base + r in bound)  # noqa: E731
        for n, r in sorted(m.exports.items()):
            if wanted(r):
                exports.append((f'{m.name}!{n}', m.base + r))
        named = set(m.exports.values())
        for o, r in sorted(m.ordinals.items()):
            if r not in named and wanted(r):
                exports.append((f'{m.name}!#{o}', m.base + r))

    # The new section: import directory, export directory, relocations.
    image_base = exe.base
    blob = bytearray(4 * len(zero_syms))

    def put(b, align=4):
        while len(blob) % align:
            blob.append(0)
        off = len(blob)
        blob.extend(b)
        return sec_va - image_base + off  # rva

    strings = {}

    def put_str(s, hint=False):
        key = (s, hint)
        if key not in strings:
            strings[key] = put((b'\0\0' if hint else b'') + s.encode('latin-1') + b'\0', 2)
        return strings[key]

    # Import descriptors: one per original descriptor (its IAT stays where it is).
    descs = []
    for dll, entries in system:
        ilt = []
        for _, sym in entries:
            ilt.append(0x80000000 | sym if isinstance(sym, int) else put_str(sym, hint=True))
        ilt_rva = put(struct.pack(f'<{len(ilt) + 1}I', *ilt, 0))
        iat_rva = entries[0][0] - image_base
        for k, (slot, _) in enumerate(entries):
            if slot != entries[0][0] + 4 * k:
                raise LinkError(f'{dll}: import address table not contiguous')
        descs.append((ilt_rva, put_str(dll), iat_rva))
    imp_rva = put(b''.join(struct.pack('<IIIII', i, 0, 0, n, a) for i, n, a in descs) + bytes(20))
    imp_size = 20 * (len(descs) + 1)

    exports.sort(key=lambda e: e[0])
    name_rvas = [put_str(n) for n, _ in exports]
    funcs_rva = put(struct.pack(f'<{len(exports)}I', *[va - image_base for _, va in exports]))
    names_rva = put(struct.pack(f'<{len(exports)}I', *name_rvas))
    ords_rva = put(struct.pack(f'<{len(exports)}H', *range(len(exports))))
    exp_name = put_str('stronghold2-merged.exe')
    exp_rva = put(struct.pack('<IIHHIIIIII', 0, 0, 0, 0, exp_name, 1, len(exports), len(exports),
                              funcs_rva, names_rva) + struct.pack('<I', ords_rva))
    exp_size = 40

    sites = sorted(m.base + r - image_base for m in mods_list for r in m.relocs)
    rel = bytearray()
    i = 0
    while i < len(sites):
        page = sites[i] & ~0xfff
        ent = []
        while i < len(sites) and sites[i] & ~0xfff == page:
            ent.append(0x3000 | (sites[i] & 0xfff))
            i += 1
        if len(ent) % 2:
            ent.append(0)
        rel += struct.pack('<II', page, 8 + 2 * len(ent)) + struct.pack(f'<{len(ent)}H', *ent)
    rel_rva = put(bytes(rel))
    rel_size = len(rel)
    while len(blob) % 0x1000:
        blob.append(0)

    # Sections: each module's header and sections, then the new one.
    secs = []  # (name, va, vsize, data, flags)
    for m in mods_list:
        tag = m.name[:3]
        if m is not exe:
            secs.append((f'{tag}.hdr', m.base, m.header_size, bytes(m.mem[:m.header_size]),
                         SCN_READ | 0x40))
        for name, rva, vsize, fl in m.sections:
            data = bytes(m.mem[rva:rva + vsize])
            # Code stays whole: the translator reads a code section in one
            # piece, which must lie within its file data. Data may end early
            # (the rest is zero-filled).
            if not fl & SCN_EXEC:
                data = data.rstrip(b'\0')
                data = data.ljust(len(data) + 3 & ~3, b'\0')  # whole words: the last may be a pointer
            sname = name if m is exe else f'{tag}{name}'[:8]
            secs.append((sname, m.base + rva, vsize, data, fl))
    secs.append(('.prelink', sec_va, len(blob), bytes(blob), SCN_READ | 0x40))

    # Headers: the section table runs past the first page; see the module doc.
    nsec = len(secs)
    opt_size = 224
    hdr_size = (0x40 + 4 + 20 + opt_size + 40 * nsec + 0x1ff) & ~0x1ff
    out = bytearray(hdr_size)
    out[0:2] = b'MZ'
    struct.pack_into('<I', out, 0x3c, 0x40)
    out[0x40:0x44] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', out, 0x44, 0x14c, nsec, 0, 0, 0, opt_size, 0x0103)
    opt = 0x58
    size_of_image = sec_va + len(blob) - image_base
    if image_base + size_of_image > HEAP_BASE:
        raise LinkError(f'the modules end at {image_base + size_of_image:#x}, in the guest heap ({HEAP_BASE:#x})')
    struct.pack_into('<HBBIIIIII', out, opt, 0x10b, 10, 0, 0, 0, 0, exe.entry_rva, 0x1000, 0)
    struct.pack_into('<IIIHHHHHHIIIIHHIIIIII', out, opt + 28, image_base, 0x1000, 0x200, 5, 1, 0, 0,
                     5, 1, 0, size_of_image, 0x1000, 0, 2, 0, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    dirs = [(0, 0)] * 16
    dirs[0] = (exp_rva, exp_size)
    dirs[1] = (imp_rva, imp_size)
    dirs[2] = exe.dirs[2]  # the executable's resources
    dirs[5] = (rel_rva, rel_size)
    dirs[9] = exe.dirs[9]  # the executable's TLS, if any
    for k, (r, s) in enumerate(dirs):
        struct.pack_into('<II', out, opt + 96 + 8 * k, r, s)
    p = opt + opt_size
    for name, va, vsize, data, fl in secs:
        raw = len(out) if data else 0
        out[p:p + 8] = name.encode('latin-1')[:8].ljust(8, b'\0')
        struct.pack_into('<IIIIIIHHI', out, p + 8, vsize, va - image_base, len(data), raw, 0, 0, 0, 0, fl)
        out += data
        while len(out) % 0x200:
            out.append(0)
        p += 40

    with open(out_path, 'wb') as f:
        f.write(out)
    if table_path:
        write_table(table_path, mods_list, exe, static_order(mods, exe))
    return mods_list


def ident(name):
    """A module name as part of a C identifier: 'stronghold crusader' -> 'stronghold_crusader'."""
    return ''.join(ch if ch.isalnum() and ch.isascii() else '_' for ch in name)


def write_table(path, mods_list, exe, order):
    loaded = {m.name for m in order}
    lines = ['// Generated by tools/prelink.py from the game files. Not for the repository.',
             '// {name, file, base, size, entry (0: none), loaded at start (in this order), exports,',
             '//  count, the modules it imports}']
    lines.append('namespace prelinked {')
    for m in mods_list:
        ex = [f'{{"{n}", 0x{m.base + r:08x}u}}' for n, r in sorted(m.exports.items())]
        ex += [f'{{"#{o}", 0x{m.base + r:08x}u}}' for o, r in sorted(m.ordinals.items())]
        lines.append(f'static const Export k_{ident(m.name)}[] = {{{", ".join(ex) or "{nullptr, 0}"}}};')
        deps = ''.join(f'"{d}", ' for d in m.deps)
        lines.append(f'static const char* const d_{ident(m.name)}[] = {{{deps}nullptr}};')
    lines.append('const Module kModules[] = {')
    for m in order + [m for m in mods_list if m.name not in loaded]:
        entry = 0 if m is exe else m.base + m.entry_rva if m.entry_rva else 0
        n = len(m.exports) + len(m.ordinals)
        lines.append(f'    {{"{m.name}", "{m.file}", 0x{m.base:08x}u, 0x{m.size:08x}u, 0x{entry:08x}u, '
                     f'{"true" if m.name in loaded else "false"}, k_{ident(m.name)}, {n}, d_{ident(m.name)}}},')
    lines.append('};')
    lines.append('const unsigned kModuleCount = sizeof(kModules) / sizeof(kModules[0]);')
    lines.append('}  // namespace prelinked')
    with open(path, 'w') as f:
        f.write('\n'.join(lines) + '\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--out', required=True)
    ap.add_argument('--table')
    ap.add_argument('--alias', action='append', default=[], metavar='DLL=MODULE',
                    help="serve DLL's imports from MODULE (msvcrt=msvcr100)")
    ap.add_argument('--zero', action='append', default=[], metavar='NAME',
                    help='bind the data import NAME, which no module exports, to a zeroed word')
    ap.add_argument('modules', nargs='+', help='the executable first, then its DLLs')
    a = ap.parse_args()
    try:
        mods = link(a.modules, a.out, a.table, aliases=a.alias, zero_syms=a.zero)
    except LinkError as e:
        sys.exit(f'prelink: {e}')
    for m in mods:
        print(f'{m.base:08x}-{m.base + m.size:08x} {m.name}')


if __name__ == '__main__':
    main()
