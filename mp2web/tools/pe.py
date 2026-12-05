"""Minimal PE32 loader: maps a set of Windows modules into one fixed 32-bit address space.

The translator works on this static layout: every module gets a final base address here, relocations
are applied, and imports between the game's own modules are resolved to absolute addresses. Imports of
modules we do not have (KERNEL32, USER32, ...) stay symbolic and become host calls.
"""
import os
import struct


class Section:
    def __init__(self, name, va, vsize, raw_off, raw_size, flags):
        self.name, self.va, self.vsize, self.raw_off, self.raw_size, self.flags = name, va, vsize, raw_off, raw_size, flags

    @property
    def executable(self):
        return bool(self.flags & 0x20000000)


class Module:
    def __init__(self, path):
        self.path = path
        self.name = os.path.basename(path).lower()
        d = open(path, 'rb').read()
        pe = struct.unpack_from('<I', d, 0x3C)[0]
        assert d[pe:pe + 4] == b'PE\0\0', path
        machine, nsec = struct.unpack_from('<HH', d, pe + 4)
        assert machine == 0x14C, 'not 32-bit x86: ' + path
        optsz = struct.unpack_from('<H', d, pe + 20)[0]
        opt = pe + 24
        assert struct.unpack_from('<H', d, opt)[0] == 0x10B
        self.entry_rva = struct.unpack_from('<I', d, opt + 16)[0]
        self.pref_base = struct.unpack_from('<I', d, opt + 28)[0]
        self.image_size = struct.unpack_from('<I', d, opt + 56)[0]
        self.is_dll = bool(struct.unpack_from('<H', d, pe + 22)[0] & 0x2000)
        hdr_size = struct.unpack_from('<I', d, opt + 60)[0]
        dirs = [struct.unpack_from('<II', d, opt + 96 + 8 * i) for i in range(16)]
        self.sections = []
        so = opt + optsz
        img = bytearray(self.image_size)
        img[:hdr_size] = d[:hdr_size]
        for i in range(nsec):
            name = d[so:so + 8].rstrip(b'\0').decode('latin1')
            vs, va, rs, ro = struct.unpack_from('<IIII', d, so + 8)
            fl = struct.unpack_from('<I', d, so + 36)[0]
            self.sections.append(Section(name, va, vs or rs, ro, rs, fl))
            n = min(rs, vs or rs)
            img[va:va + n] = d[ro:ro + n]
            so += 40
        self.image = img
        self.base = self.pref_base
        self.dirs = dirs
        self.reloc_rvas = self._parse_relocs()
        self.exports, self.export_ords = self._parse_exports()
        self.imports = self._parse_imports()  # list of (dll, name_or_ordinal, iat_rva)

    # -- helpers ------------------------------------------------------------------------------------
    def u32(self, rva):
        return struct.unpack_from('<I', self.image, rva)[0]

    def cstr(self, rva):
        e = self.image.index(b'\0', rva)
        return self.image[rva:e].decode('latin1')

    def section_of(self, rva):
        for s in self.sections:
            if s.va <= rva < s.va + s.vsize:
                return s
        return None

    def is_code(self, rva):
        s = self.section_of(rva)
        return bool(s and s.executable)

    def _parse_relocs(self):
        rva, size = self.dirs[5]
        out = []
        o, end = rva, rva + size
        while rva and o < end:
            page, blk = struct.unpack_from('<II', self.image, o)
            if blk < 8:
                break
            for i in range((blk - 8) // 2):
                e = struct.unpack_from('<H', self.image, o + 8 + 2 * i)[0]
                if e >> 12 == 3:
                    out.append(page + (e & 0xFFF))
            o += blk
        return out

    def _parse_exports(self):
        rva, size = self.dirs[0]
        names, ords = {}, {}
        if not rva:
            return names, ords
        base_ord, nfunc, nname, afunc, aname, aord = struct.unpack_from('<IIIIII', self.image, rva + 16)
        funcs = [self.u32(afunc + 4 * i) for i in range(nfunc)]
        for i, f in enumerate(funcs):
            if f and not (rva <= f < rva + size):  # skip forwarders
                ords[base_ord + i] = f
        for i in range(nname):
            n = self.cstr(self.u32(aname + 4 * i))
            idx = struct.unpack_from('<H', self.image, aord + 2 * i)[0]
            f = funcs[idx]
            if f and not (rva <= f < rva + size):
                names[n] = f
        return names, ords

    def _parse_imports(self):
        rva, _ = self.dirs[1]
        out = []
        o = rva
        while rva:
            oft, _, _, nrva, ft = struct.unpack_from('<IIIII', self.image, o)
            if not nrva:
                break
            dll = self.cstr(nrva).lower()
            t, i = (oft or ft), 0
            while True:
                v = self.u32(t + 4 * i)
                if not v:
                    break
                sym = (v & 0xFFFF) if v & 0x80000000 else self.cstr(v + 2)
                out.append((dll, sym, ft + 4 * i))
                i += 1
            o += 20
        return out

    def rebase(self, new_base):
        delta = (new_base - self.base) & 0xFFFFFFFF
        if delta:
            assert self.reloc_rvas or not self.is_dll, self.name + ' cannot be rebased'
            for r in self.reloc_rvas:
                struct.pack_into('<I', self.image, r, (self.u32(r) + delta) & 0xFFFFFFFF)
        self.base = new_base


class Program:
    """All modules of the game laid out in one address space."""

    def __init__(self, folder, first_dll_base=0x10000000):
        self.modules = {}
        for fn in sorted(os.listdir(folder), key=str.lower):
            if fn.lower().endswith(('.exe', '.dll')):
                m = Module(os.path.join(folder, fn))
                self.modules[m.name] = m
        nxt = first_dll_base
        for m in self.modules.values():
            if m.is_dll:
                m.rebase(nxt)
                nxt = (nxt + m.image_size + 0xFFFF) & ~0xFFFF
        self.top = nxt
        # Resolve imports between our own modules; the rest are host imports.
        self.host_imports = {}  # (dll, sym) -> list of IAT addresses
        self.iat = {}           # IAT address -> ('guest', addr) | ('host', dll, sym)
        for m in self.modules.values():
            for dll, sym, iat_rva in m.imports:
                tgt = self.modules.get(dll)
                addr = m.base + iat_rva
                if tgt:
                    rva = tgt.export_ords.get(sym) if isinstance(sym, int) else tgt.exports.get(sym)
                    if rva is None:
                        raise KeyError(f'{m.name}: {dll}!{sym} not exported')
                    struct.pack_into('<I', m.image, iat_rva, tgt.base + rva)
                    self.iat[addr] = ('guest', tgt.base + rva)
                else:
                    self.host_imports.setdefault((dll, sym), []).append(addr)
                    self.iat[addr] = ('host', dll, sym)

    def module_at(self, addr):
        for m in self.modules.values():
            if m.base <= addr < m.base + m.image_size:
                return m
        return None

    def is_code(self, addr):
        m = self.module_at(addr)
        return bool(m and m.is_code(addr - m.base))
