"""Static x86 -> C translator for the game's modules.

  lift.py <game folder> <out folder> [--modules a.dll,b.dll] [--chunk N]

Phase 1 finds every function entry (exports, call targets, code pointers in data and in immediates).
Phase 2 emits one C function per entry: `void f_<addr>(Cpu *c)`. All guest state is in Cpu and guest
memory, so a jump to another function is the same as calling it and returning.
"""
import argparse
import collections
import os
import struct
import sys

import capstone
from capstone import x86 as X

from pe import Program

FC, FP, FA, FZ, FS, FO = 1, 2, 4, 8, 16, 32
ALL = 63
CC = {
    'o': ('c->of', FO), 'no': ('!c->of', FO), 'b': ('c->cf', FC), 'ae': ('!c->cf', FC),
    'e': ('c->zf', FZ), 'ne': ('!c->zf', FZ), 'be': ('(c->cf|c->zf)', FC | FZ), 'a': ('!(c->cf|c->zf)', FC | FZ),
    's': ('c->sf', FS), 'ns': ('!c->sf', FS), 'p': ('c->pf', FP), 'np': ('!c->pf', FP),
    'l': ('(c->sf!=c->of)', FS | FO), 'ge': ('(c->sf==c->of)', FS | FO),
    'le': ('(c->zf|(c->sf!=c->of))', FZ | FS | FO), 'g': ('(!c->zf&(c->sf==c->of))', FZ | FS | FO),
}
R32 = ('eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi')
R16 = {'ax': 'eax', 'cx': 'ecx', 'dx': 'edx', 'bx': 'ebx', 'sp': 'esp', 'bp': 'ebp', 'si': 'esi', 'di': 'edi'}
R8L = {'al': 'eax', 'cl': 'ecx', 'dl': 'edx', 'bl': 'ebx'}
R8H = {'ah': 'eax', 'ch': 'ecx', 'dh': 'edx', 'bh': 'ebx'}
PFX = {0x66, 0x67, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65, 0xF0, 0xF2, 0xF3}
JCC = {'j' + k: k for k in CC}
SETCC = {'set' + k: k for k in CC}
CMOV = {'cmov' + k: k for k in CC}
STRING_OPS = {0xA4, 0xA5, 0xA6, 0xA7, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF}
REG, IMM, MEM = X.X86_OP_REG, X.X86_OP_IMM, X.X86_OP_MEM


MMX_OPS = set('''emms movd movq paddb paddw paddd paddq psubb psubw psubd psubq paddsb paddsw psubsb psubsw paddusb paddusw psubusb
    psubusw pmullw pmulhw pmaddwd pcmpeqb pcmpeqw pcmpeqd pcmpgtb pcmpgtw pcmpgtd pand pandn por pxor psllw pslld psllq psrlw psrld
    psrlq psraw psrad packsswb packuswb packssdw punpcklbw punpcklwd punpckldq punpckhbw punpckhwd punpckhdq'''.split())
MMX_MODULES = {'binkw32.dll'}  # modules told the CPU has MMX: Bink shows no picture without it


class Unimpl(Exception):
    pass


def split(ins):
    """(prefix bytes, bytes from the opcode on)"""
    b = ins.bytes
    i = 0
    while i < len(b) - 1 and (b[i] in PFX or (b[i] == 0x9B and 0xD8 <= b[i + 1] <= 0xDF)):
        i += 1
    return set(b[:i]), b[i:]


def mnem(ins):
    return ins.mnemonic.split()[-1]


def is_fpu(body):
    return 0xD8 <= body[0] <= 0xDF


def is_string(ins, body):
    return body[0] in STRING_OPS and mnem(ins)[:4] in ('movs', 'cmps', 'stos', 'lods', 'scas')


def put(path, text):
    """Write only when the content changed, so the build recompiles only what moved."""
    try:
        if open(path).read() == text:
            return
    except OSError:
        pass
    with open(path, 'w') as f:
        f.write(text)


class Lifter:
    def __init__(self, prog, modules):
        self.prog = prog
        self.mods = [prog.modules[n] for n in modules]
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.strong = set()
        self.weak = set()
        self.reloc_at = set()
        for m in prog.modules.values():
            self.reloc_at.update(m.base + r for r in m.reloc_rvas)
        self.stats = collections.Counter()
        self.unimpl = collections.Counter()

    # ---- decoding ---------------------------------------------------------------------------------
    def dis(self, m, addr):
        rva = addr - m.base
        if not m.is_code(rva):
            return None
        return next(self.md.disasm(bytes(m.image[rva:rva + 16]), addr, 1), None)

    def jump_table(self, m, ins):
        """Targets of `jmp [reg*4 + table]`, or None."""
        o = ins.operands[0]
        if o.type != MEM or not o.mem.index or o.mem.scale != 4 or o.mem.base:
            return None
        t0 = o.mem.disp & 0xFFFFFFFF
        out = []
        # Forward from the table base, and backward too: hand-written copies index their tables with negative counts.
        def valid(tb):
            if not (m.base <= tb < m.base + m.image_size - 4) or (m.reloc_rvas and tb not in self.reloc_at):
                return False
            return m.is_code(m.u32(tb - m.base) - m.base)
        # Forward from the table base (or one past it: some tables are indexed from 1), and backward too:
        # hand-written copies index their tables with negative counts.
        for step, limit in ((4, 4096), (-4, 64)):
            tb = (t0 if valid(t0) else t0 + 4) if step > 0 else t0 - 4
            k = 0
            while k < limit and m.base <= tb < m.base + m.image_size - 4:
                if m.reloc_rvas and tb not in self.reloc_at:
                    break
                t = m.u32(tb - m.base)
                if not m.is_code(t - m.base):
                    break
                out.append(t)
                tb += step
                k += 1
        return out or None

    def imm_seeds(self, m, ins):
        """Code addresses taken as immediates (callbacks, handlers)."""
        for o in ins.operands:
            if o.type == IMM and o.size == 4:
                v = o.imm & 0xFFFFFFFF
                if m.base <= v < m.base + m.image_size and m.is_code(v - m.base):
                    if m.reloc_rvas:
                        if any((ins.address + k) in self.reloc_at for k in range(1, ins.size - 3)):
                            yield v
                    elif mnem(ins) in ('push', 'mov'):
                        yield v

    def discover(self):
        for m in self.mods:
            strong, weak = set(), set()
            if m.entry_rva:
                strong.add(m.base + m.entry_rva)
            strong.update(m.base + r for r in m.exports.values())
            strong.update(m.base + r for r in m.export_ords.values())
            if m.reloc_rvas:
                for r in m.reloc_rvas:
                    t = m.u32(r)
                    if not m.is_code(r) and m.base <= t < m.base + m.image_size and m.is_code(t - m.base):
                        weak.add(t)
            else:
                for s in m.sections:
                    if s.executable:
                        continue
                    for o in range(s.va, s.va + min(s.vsize, s.raw_size) - 3, 4):
                        t = m.u32(o)
                        if m.base <= t < m.base + m.image_size and m.is_code(t - m.base):
                            weak.add(t)
            seen = set()
            work = list(strong | weak)
            while work:
                a = work.pop()
                while a not in seen:
                    ins = self.dis(m, a)
                    if ins is None:
                        break
                    seen.add(a)
                    for v in self.imm_seeds(m, ins):
                        if v not in weak and v not in strong:
                            weak.add(v)
                            work.append(v)
                    i = ins.id
                    if i == X.X86_INS_CALL:
                        o = ins.operands[0]
                        if o.type == IMM:
                            t = o.imm & 0xFFFFFFFF
                            if m.is_code(t - m.base) and t != a + ins.size and t not in strong:
                                strong.add(t)
                                work.append(t)
                    elif i == X.X86_INS_JMP:
                        o = ins.operands[0]
                        if o.type == IMM:
                            work.append(o.imm & 0xFFFFFFFF)
                        else:
                            work.extend(self.jump_table(m, ins) or ())
                        break
                    elif X.X86_GRP_JUMP in ins.groups:
                        work.append(ins.operands[0].imm & 0xFFFFFFFF)
                    elif i in (X.X86_INS_RET, X.X86_INS_RETF, X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_IRETD):
                        break
                    a += ins.size
            self.strong |= strong
            self.weak |= weak - strong
            self.stats['instructions reachable'] += len(seen)

    def decode_func(self, m, entry):
        """All instructions of the function at `entry`: {addr: ins or None}, the jump targets, successors."""
        insns, targets, succ = {}, {entry}, {}
        work = [entry]
        tail = lambda t: t != entry and t in self.strong
        while work:
            a = work.pop()
            while a not in insns:
                ins = self.dis(m, a)
                insns[a] = ins
                if ins is None:
                    succ[a] = []
                    break
                nxt = a + ins.size
                i = ins.id
                if i == X.X86_INS_JMP:
                    o = ins.operands[0]
                    tab = None
                    if o.type == IMM:
                        t = o.imm & 0xFFFFFFFF
                        local = [] if tail(t) or not m.is_code(t - m.base) else [t]
                    else:
                        tab = self.jump_table(m, ins)
                        local = sorted(set(tab or ()))
                    targets.update(local)
                    work.extend(local)
                    succ[a] = local
                    break
                if i in (X.X86_INS_RET, X.X86_INS_RETF, X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_IRETD):
                    succ[a] = []
                    break
                succ[a] = [nxt]
                if X.X86_GRP_JUMP in ins.groups and ins.operands and ins.operands[0].type == IMM:
                    t = ins.operands[0].imm & 0xFFFFFFFF
                    if not tail(t) and m.is_code(t - m.base):
                        targets.add(t)
                        work.append(t)
                        succ[a].append(t)
                a = nxt
        return insns, targets, succ

    # ---- flags ------------------------------------------------------------------------------------
    def flag_info(self, ins, exits):
        """(flags read, flags always overwritten). `exits`: control leaves the function here."""
        if ins is None:
            return 0, 0
        pfx, body = split(ins)
        mn = mnem(ins)
        use = ALL if exits else 0
        if is_fpu(body):
            if len(body) > 1 and body[1] >= 0xC0:
                op, mr = body[0], body[1]
                if op in (0xDB, 0xDF) and (mr & 0xF8) in (0xE8, 0xF0):
                    return use, ALL
                if op in (0xDA, 0xDB) and mr < 0xE0:
                    return use | (FC, FZ, FC | FZ, FP)[(mr >> 3) & 3], 0
            return use, 0
        if is_string(ins, body):
            if body[0] in (0xA6, 0xA7, 0xAE, 0xAF):
                return use, (0 if pfx & {0xF2, 0xF3} else ALL)
            return use, 0
        if mn in JCC:
            return use | CC[JCC[mn]][1], 0
        if mn in SETCC:
            return use | CC[SETCC[mn]][1], 0
        if mn in CMOV:
            return use | CC[CMOV[mn]][1], 0
        if mn in ('add', 'sub', 'cmp', 'and', 'or', 'xor', 'test', 'neg', 'xadd', 'cmpxchg', 'imul', 'mul', 'popfd', 'bsf', 'bsr'):
            return use, ALL
        if mn in ('adc', 'sbb'):
            return use | FC, ALL
        if mn in ('inc', 'dec'):
            return use, ALL & ~FC
        if mn in ('shl', 'sal', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr', 'shld', 'shrd'):
            cnt = ins.operands[-1] if len(ins.operands) > 1 else None
            const = cnt is None or (cnt.type == IMM and cnt.imm & 31)
            u = use | (FC if mn in ('rcl', 'rcr') else 0)
            if not const:
                return u, 0
            return u, (FC | FO if mn in ('rol', 'ror', 'rcl', 'rcr') else ALL)
        if mn in ('bt', 'bts', 'btr', 'btc', 'clc', 'stc'):
            return use, FC
        if mn == 'cmc':
            return use | FC, FC
        if mn == 'sahf':
            return use, FS | FZ | FA | FP | FC
        if mn == 'lahf':
            return use | FS | FZ | FA | FP | FC, 0
        if mn == 'pushfd':
            return ALL, 0
        if mn in ('loope', 'loopne'):
            return use | FZ, 0
        return use, 0

    def liveness(self, insns, succ, m, entry):
        exits = {}
        for a, ins in insns.items():
            if ins is None:
                exits[a] = False
                continue
            i = ins.id
            leaves = i in (X.X86_INS_RET, X.X86_INS_RETF) or (i == X.X86_INS_JMP and not succ[a])
            if X.X86_GRP_JUMP in ins.groups and i != X.X86_INS_JMP and len(succ[a]) < 2:
                leaves = True  # conditional jump out of the function
            exits[a] = leaves
        info = {a: self.flag_info(ins, exits[a]) for a, ins in insns.items()}
        live_in = dict.fromkeys(insns, 0)
        live_out = dict.fromkeys(insns, 0)
        order = sorted(insns, reverse=True)
        changed = True
        while changed:
            changed = False
            for a in order:
                out = 0
                for s in succ[a]:
                    out |= live_in.get(s, ALL)
                use, kill = info[a]
                inn = use | (out & ~kill)
                if out != live_out[a] or inn != live_in[a]:
                    live_out[a], live_in[a] = out, inn
                    changed = True
        return live_out

    # ---- operands ---------------------------------------------------------------------------------
    def rget(self, name):
        if name in R32:
            return f'c->{name}'
        if name in R16:
            return f'(uint16_t)c->{R16[name]}'
        if name in R8L:
            return f'(uint8_t)c->{R8L[name]}'
        if name in R8H:
            return f'(uint8_t)(c->{R8H[name]} >> 8)'
        raise Unimpl('reg ' + name)

    def rset(self, name, v):
        if name in R32:
            return f'c->{name} = {v}; '
        if name in R16:
            return f'c->{R16[name]} = (c->{R16[name]} & 0xFFFF0000u) | (uint16_t)({v}); '
        if name in R8L:
            return f'c->{R8L[name]} = (c->{R8L[name]} & 0xFFFFFF00u) | (uint8_t)({v}); '
        if name in R8H:
            return f'c->{R8H[name]} = (c->{R8H[name]} & 0xFFFF00FFu) | ((uint32_t)(uint8_t)({v}) << 8); '
        raise Unimpl('reg ' + name)

    def ea(self, ins, op):
        mm = op.mem
        parts = []
        for r, sc in ((mm.base, 1), (mm.index, mm.scale)):
            if r:
                n = ins.reg_name(r)
                if n not in R32:
                    raise Unimpl('16-bit addressing')
                parts.append(f'c->{n}' if sc == 1 else f'c->{n}*{sc}')
        d = mm.disp & 0xFFFFFFFF
        if d or not parts:
            parts.append(f'{d:#x}u')
        if mm.segment == X.X86_REG_FS:
            parts.append('c->fs_base')
        elif mm.segment == X.X86_REG_GS:
            raise Unimpl('gs segment')
        return ' + '.join(parts)

    def pre(self, ins):
        return ''.join(f'uint32_t m{i} = {self.ea(ins, o)}; ' for i, o in enumerate(ins.operands) if o.type == MEM)

    def rd(self, ins, i, size=None):
        o = ins.operands[i]
        if o.type == REG:
            return self.rget(ins.reg_name(o.reg))
        if o.type == IMM:
            return f'{o.imm & ((1 << (8 * (size or o.size))) - 1):#x}u'
        if o.size not in (1, 2, 4):
            raise Unimpl('operand size')
        return f'r{8 * o.size}(m{i})'

    def wr(self, ins, i, v):
        o = ins.operands[i]
        if o.type == REG:
            return self.rset(ins.reg_name(o.reg), v)
        if o.size not in (1, 2, 4):
            raise Unimpl('operand size')
        return f'w{8 * o.size}(m{i}, {v}); '

    # ---- flag code ----------------------------------------------------------------------------------
    @staticmethod
    def f_zsp(bits, live):
        s = ''
        if live & FZ:
            s += 'c->zf = r == 0; '
        if live & FS:
            s += f'c->sf = (r >> {bits - 1}) & 1; '
        if live & FP:
            s += 'c->pf = PARITY(r); '
        return s

    def f_add(self, bits, live, keep_cf=False):
        s = ''
        if live & FC and not keep_cf:
            s += f'c->cf = (t >> {bits}) & 1; '
        if live & FO:
            s += f'c->of = (((a ^ r) & (b ^ r)) >> {bits - 1}) & 1; '
        if live & FA:
            s += 'c->af = ((a ^ b ^ r) >> 4) & 1; '
        return s + self.f_zsp(bits, live)

    def f_sub(self, bits, live, keep_cf=False):
        s = ''
        if live & FC and not keep_cf:
            s += f'c->cf = (t >> {bits}) & 1; '
        if live & FO:
            s += f'c->of = (((a ^ b) & (a ^ r)) >> {bits - 1}) & 1; '
        if live & FA:
            s += 'c->af = ((a ^ b ^ r) >> 4) & 1; '
        return s + self.f_zsp(bits, live)

    def f_logic(self, bits, live):
        s = ''
        if live & FC:
            s += 'c->cf = 0; '
        if live & FO:
            s += 'c->of = 0; '
        if live & FA:
            s += 'c->af = 0; '
        return s + self.f_zsp(bits, live)

    # ---- instructions -------------------------------------------------------------------------------
    def gen(self, m, ins, live, fn):
        """C for one instruction (no control flow). Raises Unimpl."""
        pfx, body = split(ins)
        if is_fpu(body):
            return self.gen_fpu(ins, body)
        if is_string(ins, body):
            return self.gen_string(ins, pfx, body, live)
        mn = mnem(ins)
        ops = ins.operands
        n = len(ops)
        if mn in MMX_OPS:
            return self.gen_mmx(ins, mn)
        bits = ops[0].size * 8 if n else 32
        T = f'uint{bits}_t'
        S = f'int{bits}_t'
        if bits not in (8, 16, 32):
            raise Unimpl(mn)
        if mn == 'lea':
            return self.wr(ins, 0, self.ea(ins, ops[1]))
        if mn == 'pop':
            if ops[0].type == MEM:
                return f'uint32_t v = r32(c->esp); c->esp += 4; uint32_t m0 = {self.ea(ins, ops[0])}; w32(m0, v);'
            if ops[0].size == 2:
                return 'uint32_t v = r16(c->esp); c->esp += 2; ' + self.wr(ins, 0, 'v')
            return f'uint32_t v = r32(c->esp); c->esp += 4; ' + self.wr(ins, 0, 'v')
        p = self.pre(ins)
        if mn == 'mov':
            return p + self.wr(ins, 0, self.rd(ins, 1, ops[0].size))
        if mn == 'movzx':
            return p + self.wr(ins, 0, self.rd(ins, 1))
        if mn == 'movsx':
            return p + self.wr(ins, 0, f'({S})(int{ops[1].size * 8}_t){self.rd(ins, 1)}')
        if mn == 'push':
            if ops[0].size == 2 and ops[0].type != IMM:
                return p + f'uint32_t v = {self.rd(ins, 0)}; c->esp -= 2; w16(c->esp, v);'
            return p + f'uint32_t v = {self.rd(ins, 0, 4)}; PUSH32(v);'
        if mn in ('add', 'adc', 'sub', 'sbb', 'cmp', 'and', 'or', 'xor', 'test'):
            s = p + f'uint32_t a = {self.rd(ins, 0)}, b = {self.rd(ins, 1, ops[0].size)}; '
            if mn in ('add', 'adc'):
                s += f'uint64_t t = (uint64_t)a + b{" + c->cf" if mn == "adc" else ""}; uint32_t r = ({T})t; '
                fl = self.f_add(bits, live)
            elif mn in ('sub', 'sbb', 'cmp'):
                s += f'uint64_t t = (uint64_t)a - b{" - c->cf" if mn == "sbb" else ""}; uint32_t r = ({T})t; '
                fl = self.f_sub(bits, live)
            else:
                s += f'uint32_t r = a {dict(test="&", xor="^", **{"and": "&", "or": "|"})[mn]} b; '
                fl = self.f_logic(bits, live)
            if mn not in ('cmp', 'test'):
                s += self.wr(ins, 0, 'r')
            return s + fl
        if mn in ('inc', 'dec'):
            s = p + f'uint32_t a = {self.rd(ins, 0)}, b = 1; uint32_t r = ({T})(a {"+" if mn == "inc" else "-"} 1); '
            return s + self.wr(ins, 0, 'r') + (self.f_add if mn == 'inc' else self.f_sub)(bits, live, keep_cf=True)
        if mn == 'neg':
            s = p + f'uint32_t a = 0, b = {self.rd(ins, 0)}; uint64_t t = (uint64_t)a - b; uint32_t r = ({T})t; '
            return s + self.wr(ins, 0, 'r') + self.f_sub(bits, live)
        if mn == 'not':
            return p + self.wr(ins, 0, f'~{self.rd(ins, 0)}')
        if mn == 'xchg':
            return p + f'uint32_t a = {self.rd(ins, 0)}, b = {self.rd(ins, 1)}; ' + self.wr(ins, 0, 'b') + self.wr(ins, 1, 'a')
        if mn == 'xadd':
            s = p + f'uint32_t a = {self.rd(ins, 0)}, b = {self.rd(ins, 1)}; uint64_t t = (uint64_t)a + b; uint32_t r = ({T})t; '
            return s + self.wr(ins, 1, 'a') + self.wr(ins, 0, 'r') + self.f_add(bits, live)
        if mn == 'cmpxchg':
            acc = {8: 'al', 16: 'ax', 32: 'eax'}[bits]
            s = p + f'uint32_t a = {self.rget(acc)}, b = {self.rd(ins, 0)}; uint64_t t = (uint64_t)a - b; uint32_t r = ({T})t; '
            s += self.f_sub(bits, ALL)
            return s + 'if (a == b) { ' + self.wr(ins, 0, self.rd(ins, 1)) + '} else { ' + self.rset(acc, 'b') + '}'
        if mn in ('shl', 'sal', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr'):
            cnt = self.rd(ins, 1) if n > 1 else '1'
            const = n == 1 or ops[1].type == IMM
            if const and n > 1 and not ops[1].imm & 31:
                return ''
            lv = live if const else ALL
            s = p + f'uint32_t a = {self.rd(ins, 0)}, n = ({cnt}) & 31; '
            b = ''
            if mn in ('shl', 'sal'):
                b += f'uint64_t t = (uint64_t)a << n; uint32_t r = ({T})t; ' + self.wr(ins, 0, 'r')
                if lv & FC:
                    b += f'c->cf = (t >> {bits}) & 1; '
                if lv & FO:
                    b += f'c->of = ((r >> {bits - 1}) ^ (uint32_t)(t >> {bits})) & 1; '
                b += self.f_zsp(bits, lv)
            elif mn == 'shr':
                b += 'uint32_t r = a >> n; ' + self.wr(ins, 0, 'r')
                if lv & FC:
                    b += 'c->cf = (a >> (n - 1)) & 1; '
                if lv & FO:
                    b += f'c->of = (a >> {bits - 1}) & 1; '
                b += self.f_zsp(bits, lv)
            elif mn == 'sar':
                b += f'int32_t sa = ({S})a; uint32_t r = ({T})(sa >> n); ' + self.wr(ins, 0, 'r')
                if lv & FC:
                    b += 'c->cf = (sa >> (n - 1)) & 1; '
                if lv & FO:
                    b += 'c->of = 0; '
                b += self.f_zsp(bits, lv)
            elif mn in ('rol', 'ror'):
                b += f'uint32_t k = n % {bits}; '
                if mn == 'rol':
                    b += f'uint32_t r = k ? ({T})((a << k) | (a >> ({bits} - k))) : a; ' + self.wr(ins, 0, 'r')
                    b += f'c->cf = r & 1; c->of = ((r >> {bits - 1}) ^ r) & 1; '
                else:
                    b += f'uint32_t r = k ? ({T})((a >> k) | (a << ({bits} - k))) : a; ' + self.wr(ins, 0, 'r')
                    b += f'c->cf = (r >> {bits - 1}) & 1; c->of = ((r >> {bits - 1}) ^ (r >> {bits - 2})) & 1; '
            else:
                w = bits + 1
                b += f'uint32_t k = n % {w}; uint64_t v = ((uint64_t)c->cf << {bits}) | a; '
                if mn == 'rcl':
                    b += f'if (k) v = ((v << k) | (v >> ({w} - k))) & {(1 << w) - 1:#x}ull; '
                else:
                    b += f'if (k) v = ((v >> k) | (v << ({w} - k))) & {(1 << w) - 1:#x}ull; '
                b += f'uint32_t r = ({T})v; ' + self.wr(ins, 0, 'r') + f'c->cf = (v >> {bits}) & 1; c->of = ((r >> {bits - 1}) ^ c->cf) & 1; '
            return s + (b if const else 'if (n) { ' + b + '}')
        if mn in ('shld', 'shrd'):
            const = ops[2].type == IMM
            if const and not ops[2].imm & 31:
                return ''
            s = p + f'uint32_t a = {self.rd(ins, 0)}, b = {self.rd(ins, 1)}, n = ({self.rd(ins, 2)}) & 31; '
            if mn == 'shld':
                b = f'uint32_t r = ({T})((a << n) | (b >> ({bits} - n))); c->cf = (a >> ({bits} - n)) & 1; '
            else:
                b = f'uint32_t r = ({T})((a >> n) | (b << ({bits} - n))); c->cf = (a >> (n - 1)) & 1; '
            b += self.wr(ins, 0, 'r') + f'c->of = ((a ^ r) >> {bits - 1}) & 1; ' + self.f_zsp(bits, ALL)
            return s + (b if const else 'if (n) { ' + b + '}')
        if mn in ('mul', 'imul') and n == 1:
            src = self.rd(ins, 0)
            if bits == 8:
                if mn == 'mul':
                    return p + f'uint32_t r = (uint32_t)(uint8_t)c->eax * {src}; ' + self.rset('ax', 'r') + 'c->cf = c->of = (r >> 8) != 0;'
                return p + f'int32_t r = (int32_t)(int8_t)c->eax * (int8_t){src}; ' + self.rset('ax', 'r') + 'c->cf = c->of = r != (int8_t)r;'
            if bits == 16:
                if mn == 'mul':
                    return p + f'uint32_t r = (uint32_t)(uint16_t)c->eax * {src}; ' + self.rset('ax', 'r') + self.rset('dx', 'r >> 16') + 'c->cf = c->of = (r >> 16) != 0;'
                return p + f'int32_t r = (int32_t)(int16_t)c->eax * (int16_t){src}; ' + self.rset('ax', 'r') + self.rset('dx', '(uint32_t)r >> 16') + 'c->cf = c->of = r != (int16_t)r;'
            if mn == 'mul':
                return p + f'uint64_t r = (uint64_t)c->eax * {src}; c->eax = (uint32_t)r; c->edx = (uint32_t)(r >> 32); c->cf = c->of = c->edx != 0;'
            return p + f'int64_t r = (int64_t)(int32_t)c->eax * (int32_t){src}; c->eax = (uint32_t)r; c->edx = (uint32_t)((uint64_t)r >> 32); c->cf = c->of = r != (int32_t)r;'
        if mn == 'imul':
            a = self.rd(ins, 0) if n == 2 else self.rd(ins, 1)
            b = self.rd(ins, 1) if n == 2 else self.rd(ins, 2, ops[0].size)
            return p + f'int64_t r = (int64_t)({S}){a} * ({S}){b}; ' + self.wr(ins, 0, f'({T})r') + f'c->cf = c->of = r != ({S})r;'
        if mn in ('div', 'idiv'):
            src = self.rd(ins, 0)
            s = p + f'uint32_t d = {src}; if (!d) rt_trap(c, {ins.address:#x}u, "division by zero"); '
            if bits == 8:
                if mn == 'div':
                    return s + 'uint32_t x = (uint16_t)c->eax; ' + self.rset('ax', '(x / d) | ((x % d) << 8)')
                return s + 'int32_t x = (int16_t)c->eax, y = (int8_t)d; ' + self.rset('ax', '((x / y) & 0xFF) | (((x % y) & 0xFF) << 8)')
            if bits == 16:
                if mn == 'div':
                    return s + 'uint32_t x = ((c->edx & 0xFFFF) << 16) | (c->eax & 0xFFFF); ' + self.rset('ax', 'x / d') + self.rset('dx', 'x % d')
                return s + 'int32_t x = (int32_t)(((c->edx & 0xFFFF) << 16) | (c->eax & 0xFFFF)), y = (int16_t)d; ' + self.rset('ax', 'x / y') + self.rset('dx', 'x % y')
            if mn == 'div':
                return s + 'uint64_t x = ((uint64_t)c->edx << 32) | c->eax; c->eax = (uint32_t)(x / d); c->edx = (uint32_t)(x % d);'
            return s + (f'int64_t x = (int64_t)(((uint64_t)c->edx << 32) | c->eax), y = (int32_t)d; '
                        f'if (y == -1) {{ c->eax = (uint32_t)(-(uint64_t)x); c->edx = 0; }} else {{ c->eax = (uint32_t)(x / y); c->edx = (uint32_t)(x % y); }}')
        if mn == 'cdq':
            return 'c->edx = (uint32_t)((int32_t)c->eax >> 31);'
        if mn == 'cwde':
            return 'c->eax = (uint32_t)(int32_t)(int16_t)c->eax;'
        if mn == 'cbw':
            return self.rset('ax', '(int16_t)(int8_t)c->eax')
        if mn == 'cwd':
            return self.rset('dx', '((int16_t)c->eax < 0 ? 0xFFFF : 0)')
        if mn == 'bswap':
            return self.wr(ins, 0, f'__builtin_bswap32({self.rd(ins, 0)})')
        if mn in ('bt', 'bts', 'btr', 'btc'):
            if ops[0].type == MEM and ops[1].type != IMM:
                # the bit index is signed and may reach outside the addressed dword
                if bits != 32:
                    raise Unimpl('bt mem16,reg')
                s = p + f'int32_t n = (int32_t)({self.rd(ins, 1)}); uint32_t e = m0 + (uint32_t)((n >> 5) * 4), k = n & 31, a = r32(e); c->cf = (a >> k) & 1; '
                if mn != 'bt':
                    s += 'w32(e, a ' + {'bts': '| (1u << k)', 'btr': '& ~(1u << k)', 'btc': '^ (1u << k)'}[mn] + '); '
                return s
            s = p + f'uint32_t a = {self.rd(ins, 0)}, k = ({self.rd(ins, 1)}) & {bits - 1}; c->cf = (a >> k) & 1; '
            if mn != 'bt':
                s += self.wr(ins, 0, 'a ' + {'bts': '| (1u << k)', 'btr': '& ~(1u << k)', 'btc': '^ (1u << k)'}[mn])
            return s
        if mn in ('bsf', 'bsr'):
            f = '__builtin_ctz(a)' if mn == 'bsf' else '31 - __builtin_clz(a)'
            return p + f'uint32_t a = {self.rd(ins, 1)}; c->zf = a == 0; if (a) {{ ' + self.wr(ins, 0, f) + '}'
        if mn in SETCC:
            return p + self.wr(ins, 0, f'({CC[SETCC[mn]][0]}) ? 1 : 0')
        if mn in CMOV:
            return p + f'if ({CC[CMOV[mn]][0]}) {{ ' + self.wr(ins, 0, self.rd(ins, 1)) + '}'
        if mn == 'leave':
            return 'c->esp = c->ebp; c->ebp = r32(c->esp); c->esp += 4;'
        if mn == 'pushal':
            return 'uint32_t sp = c->esp; PUSH32(c->eax); PUSH32(c->ecx); PUSH32(c->edx); PUSH32(c->ebx); PUSH32(sp); PUSH32(c->ebp); PUSH32(c->esi); PUSH32(c->edi);'
        if mn == 'popal':
            return ('c->edi = r32(c->esp); c->esi = r32(c->esp + 4); c->ebp = r32(c->esp + 8); c->ebx = r32(c->esp + 16); '
                    'c->edx = r32(c->esp + 20); c->ecx = r32(c->esp + 24); c->eax = r32(c->esp + 28); c->esp += 32;')
        if mn == 'pushaw':
            return ('uint32_t sp = c->esp; c->esp -= 16; w16(sp - 2, c->eax); w16(sp - 4, c->ecx); w16(sp - 6, c->edx); w16(sp - 8, c->ebx); '
                    'w16(sp - 10, sp); w16(sp - 12, c->ebp); w16(sp - 14, c->esi); w16(sp - 16, c->edi);')
        if mn == 'popaw':
            return (self.rset('di', 'r16(c->esp)') + self.rset('si', 'r16(c->esp + 2)') + self.rset('bp', 'r16(c->esp + 4)')
                    + self.rset('bx', 'r16(c->esp + 8)') + self.rset('dx', 'r16(c->esp + 10)') + self.rset('cx', 'r16(c->esp + 12)')
                    + self.rset('ax', 'r16(c->esp + 14)') + 'c->esp += 16;')
        if mn == 'pushfd':  # c->efl keeps the ID bit, which CPU detection code toggles to see whether CPUID exists
            return 'PUSH32(0x202u | c->efl | c->cf | (c->pf << 2) | (c->af << 4) | (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11));'
        if mn == 'popfd':
            return ('uint32_t v = r32(c->esp); c->esp += 4; c->cf = v & 1; c->pf = (v >> 2) & 1; c->af = (v >> 4) & 1; '
                    'c->zf = (v >> 6) & 1; c->sf = (v >> 7) & 1; c->df = (v >> 10) & 1; c->of = (v >> 11) & 1; c->efl = v & 0x200000u;')
        if mn == 'sahf':
            return 'uint32_t v = c->eax >> 8; c->cf = v & 1; c->pf = (v >> 2) & 1; c->af = (v >> 4) & 1; c->zf = (v >> 6) & 1; c->sf = (v >> 7) & 1;'
        if mn == 'lahf':
            return self.rset('ah', '2 | c->cf | (c->pf << 2) | (c->af << 4) | (c->zf << 6) | (c->sf << 7)')
        if mn == 'cld':
            return 'c->df = 0;'
        if mn == 'std':
            return 'c->df = 1;'
        if mn == 'clc':
            return 'c->cf = 0;'
        if mn == 'stc':
            return 'c->cf = 1;'
        if mn == 'cmc':
            return 'c->cf ^= 1;'
        if mn in ('nop', 'wait', 'fwait', 'pause'):
            return ''
        if mn == 'xlatb':
            return self.rset('al', 'r8(c->ebx + (uint8_t)c->eax)')
        if mn == 'cpuid':
            return 'rt_cpuid_mmx(c);' if m.name in MMX_MODULES else 'rt_cpuid(c);'
        if mn == 'rdtsc':
            return 'rt_rdtsc(c);'
        raise Unimpl(mn)

    def gen_string(self, ins, pfx, body, live):
        opc = body[0]
        n = 1 if not opc & 1 else (2 if 0x66 in pfx else 4)
        bits = n * 8
        T = f'uint{bits}_t'
        rep = bool(pfx & {0xF2, 0xF3})
        acc = f'({T})c->eax'
        s = f'int32_t d = c->df ? -{n} : {n}; '
        if opc in (0xA4, 0xA5, 0xAA, 0xAB, 0xAC, 0xAD):
            if opc in (0xA4, 0xA5):
                b = f'w{bits}(c->edi, r{bits}(c->esi)); c->esi += d; c->edi += d; '
            elif opc in (0xAA, 0xAB):
                b = f'w{bits}(c->edi, {acc}); c->edi += d; '
            else:
                b = self.rset({1: 'al', 2: 'ax', 4: 'eax'}[n], f'r{bits}(c->esi)') + 'c->esi += d; '
            return s + (f'while (c->ecx) {{ {b}c->ecx--; }}' if rep else b)
        if opc in (0xA6, 0xA7):
            step = f'a = r{bits}(c->esi); b = r{bits}(c->edi); c->esi += d; c->edi += d; '
        else:
            step = f'a = {acc}; b = r{bits}(c->edi); c->edi += d; '
        fl = f'uint64_t t = (uint64_t)a - b; uint32_t r = ({T})t; '
        if not rep:
            return s + 'uint32_t a, b; ' + step + fl + self.f_sub(bits, live)
        want = 1 if 0xF3 in pfx else 0
        return (s + 'uint32_t a = 0, b = 0; int did = 0; while (c->ecx) { ' + step + f'c->ecx--; did = 1; if ((a == b) != {want}) break; }} '
                + 'if (did) { ' + fl + self.f_sub(bits, ALL) + '}')

    def gen_mmx(self, ins, mn):
        """MMX. Registers live in c->mm[], apart from the x87 stack, so emms has nothing to do."""
        if mn == 'emms':
            return ''
        ops = ins.operands
        names = [ins.reg_name(o.reg) if o.type == REG else '' for o in ops]
        if any(nm.startswith('xmm') for nm in names) or len(ops) != 2:
            raise Unimpl(mn)
        mm = [f'c->mm[{nm[2]}]' if nm.startswith('mm') else None for nm in names]
        if not any(mm):
            raise Unimpl(mn)
        p = self.pre(ins)
        if mn == 'movd':
            if mm[0]:
                return p + f'{mm[0]} = (uint32_t)({self.rd(ins, 1)});'
            return p + self.wr(ins, 0, f'(uint32_t){mm[1]}')
        if mn == 'movq':
            if mm[0]:
                return p + f'{mm[0]} = {mm[1] or "r64(m1)"};'
            return p + f'w64(m0, {mm[1]});'
        if not mm[0]:
            raise Unimpl(mn)
        if ops[1].type == IMM:
            src = f'{ops[1].imm & 0xFF}u'
        elif ops[1].type == MEM:
            src = 'r64(m1)'
        elif mm[1]:
            src = mm[1]
        else:
            raise Unimpl(mn)
        return p + f'{mm[0]} = mmx_{mn}({mm[0]}, {src});'

    def gen_fpu(self, ins, body):
        op, mr = body[0], body[1]
        reg, i = (mr >> 3) & 7, mr & 7
        ar = ('ST(0) += v;', 'ST(0) *= v;', 'fcom(c, ST(0), v);', 'fcom(c, ST(0), v); FPOP();',
              'ST(0) -= v;', 'ST(0) = v - ST(0);', 'ST(0) /= v;', 'ST(0) = v / ST(0);')
        if mr < 0xC0:
            p = self.pre(ins)
            A = next(f'm{k}' for k, o in enumerate(ins.operands) if o.type == MEM)
            if op in (0xD8, 0xDC, 0xDA, 0xDE):
                v = {0xD8: f'rf32({A})', 0xDC: f'rf64({A})', 0xDA: f'(double)(int32_t)r32({A})', 0xDE: f'(double)(int16_t)r16({A})'}[op]
                return p + f'double v = {v}; ' + ar[reg]
            t = {
                (0xD9, 0): f'fpush(c, rf32({A}));', (0xD9, 2): f'wf32({A}, ST(0));', (0xD9, 3): f'wf32({A}, ST(0)); FPOP();',
                (0xD9, 5): f'c->fcw = r16({A});', (0xD9, 7): f'w16({A}, c->fcw);',
                (0xDB, 0): f'fpush(c, (double)(int32_t)r32({A}));', (0xDB, 1): f'w32({A}, (uint32_t)(int32_t)trunc(ST(0))); FPOP();',
                (0xDB, 2): f'w32({A}, f2i32(c, ST(0)));', (0xDB, 3): f'w32({A}, f2i32(c, ST(0))); FPOP();',
                (0xDB, 5): f'fpush(c, rf80({A}));', (0xDB, 7): f'wf80({A}, ST(0)); FPOP();',
                (0xDD, 0): f'fpush(c, rf64({A}));', (0xDD, 2): f'wf64({A}, ST(0));', (0xDD, 3): f'wf64({A}, ST(0)); FPOP();',
                (0xDD, 7): f'w16({A}, FSW(c));',
                (0xDF, 0): f'fpush(c, (double)(int16_t)r16({A}));', (0xDF, 2): f'w16({A}, f2i16(c, ST(0)));',
                (0xDF, 3): f'w16({A}, f2i16(c, ST(0))); FPOP();', (0xDF, 5): f'fpush(c, (double)(int64_t)r64({A}));',
                (0xDF, 7): f'w64({A}, f2i64(c, ST(0))); FPOP();',
            }.get((op, reg))
            if t is None:
                raise Unimpl(ins.mnemonic)
            return p + t
        si = f'ST({i})'
        hi = mr & 0xF8
        if op == 0xD8:
            return f'double v = {si}; ' + ar[reg]
        if op == 0xD9:
            if hi == 0xC0:
                return f'fpush(c, {si});'
            if hi == 0xC8:
                return f'double t = ST(0); ST(0) = {si}; {si} = t;'
            t = {
                0xD0: '', 0xE0: 'ST(0) = -ST(0);', 0xE1: 'ST(0) = fabs(ST(0));', 0xE4: 'fcom(c, ST(0), 0.0);', 0xE5: 'rt_fxam(c);',
                0xE8: 'fpush(c, 1.0);', 0xE9: 'fpush(c, 3.321928094887362347);', 0xEA: 'fpush(c, 1.442695040888963407);',
                0xEB: 'fpush(c, 3.141592653589793238);', 0xEC: 'fpush(c, 0.301029995663981195);', 0xED: 'fpush(c, 0.693147180559945309);',
                0xEE: 'fpush(c, 0.0);', 0xF0: 'ST(0) = exp2(ST(0)) - 1.0;', 0xF1: 'ST(1) = ST(1) * log2(ST(0)); FPOP();',
                0xF2: 'ST(0) = tan(ST(0)); fpush(c, 1.0); c->fsw &= ~0x400;', 0xF3: 'ST(1) = atan2(ST(1), ST(0)); FPOP();',
                0xF5: 'rt_fprem(c, 1);', 0xF6: 'c->top = (c->top - 1) & 7;', 0xF7: 'c->top = (c->top + 1) & 7;', 0xF8: 'rt_fprem(c, 0);',
                0xF9: 'ST(1) = ST(1) * log2(1.0 + ST(0)); FPOP();', 0xFA: 'ST(0) = sqrt(ST(0));',
                0xFB: 'double t = ST(0); ST(0) = sin(t); fpush(c, cos(t)); c->fsw &= ~0x400;', 0xFC: 'ST(0) = fround(c, ST(0));',
                0xFD: 'ST(0) = scalbn(ST(0), (int)trunc(ST(1)));', 0xFE: 'ST(0) = sin(ST(0)); c->fsw &= ~0x400;',
                0xFF: 'ST(0) = cos(ST(0)); c->fsw &= ~0x400;',
            }.get(mr)
            if t is None:
                raise Unimpl(ins.mnemonic)
            return t
        if op in (0xDA, 0xDB) and mr < 0xE0:
            cond = ('c->cf', 'c->zf', '(c->cf|c->zf)', 'c->pf')[(mr >> 3) & 3]
            return f'if ({"!" if op == 0xDB else ""}{cond}) ST(0) = {si};'
        if op == 0xDA and mr == 0xE9:
            return 'fcom(c, ST(0), ST(1)); FPOP(); FPOP();'
        if op == 0xDB:
            if mr == 0xE2:
                return ''
            if mr == 0xE3:
                return 'c->fcw = 0x37F; c->fsw = 0; c->top = 0;'
            if hi in (0xE8, 0xF0):
                return f'fcomi(c, ST(0), {si});'
        if op == 0xDC:
            t = {0xC0: f'{si} += ST(0);', 0xC8: f'{si} *= ST(0);', 0xD0: f'fcom(c, ST(0), {si});', 0xD8: f'fcom(c, ST(0), {si}); FPOP();',
                 0xE0: f'{si} = ST(0) - {si};', 0xE8: f'{si} -= ST(0);', 0xF0: f'{si} = ST(0) / {si};', 0xF8: f'{si} /= ST(0);'}
            return t[hi]
        if op == 0xDD:
            t = {0xC0: '', 0xD0: f'{si} = ST(0);', 0xD8: f'{si} = ST(0); FPOP();', 0xE0: f'fcom(c, ST(0), {si});', 0xE8: f'fcom(c, ST(0), {si}); FPOP();'}.get(hi)
            if t is not None:
                return t
        if op == 0xDE:
            if mr == 0xD9:
                return 'fcom(c, ST(0), ST(1)); FPOP(); FPOP();'
            t = {0xC0: f'{si} += ST(0);', 0xC8: f'{si} *= ST(0);', 0xE0: f'{si} = ST(0) - {si};', 0xE8: f'{si} -= ST(0);',
                 0xF0: f'{si} = ST(0) / {si};', 0xF8: f'{si} /= ST(0);'}.get(hi)
            if t is not None:
                return t + ' FPOP();'
        if op == 0xDF:
            if mr == 0xE0:
                return self.rset('ax', 'FSW(c)')
            if hi in (0xE8, 0xF0):
                return f'fcomi(c, ST(0), {si}); FPOP();'
        raise Unimpl(ins.mnemonic)

    # ---- functions ----------------------------------------------------------------------------------
    def call_to(self, t):
        return f'f_{t:08x}(c);' if t in self.emitted else f'rt_call(c, {t:#x}u);'

    def emit_func(self, m, entry):
        insns, targets, succ = self.decode_func(m, entry)
        live = self.liveness(insns, succ, m, entry)
        out = [f'void f_{entry:08x}(Cpu *c) {{']
        addrs = sorted(insns)
        if addrs[0] != entry:
            out.append(f'  goto L_{entry:08x};')
        for k, a in enumerate(addrs):
            ins = insns[a]
            lab = f'L_{a:08x}: ' if a in targets else ''
            if ins is None:
                out.append(f'  {lab}rt_trap(c, {a:#x}u, "undecodable");')
                continue
            self.stats['instructions emitted'] += 1
            nxt = a + ins.size
            i = ins.id
            mn = mnem(ins)
            term = False
            try:
                if i == X.X86_INS_CALL:
                    o = ins.operands[0]
                    if o.type == IMM:
                        t = o.imm & 0xFFFFFFFF
                        body = f'PUSH32({nxt:#x}u);' if t == nxt else f'PUSH32({nxt:#x}u); {self.call_to(t)}'
                    else:
                        body = self.pre(ins) + f'uint32_t t = {self.rd(ins, 0)}; PUSH32({nxt:#x}u); rt_call(c, t);'
                elif i == X.X86_INS_JMP:
                    o = ins.operands[0]
                    term = True
                    if o.type == IMM:
                        t = o.imm & 0xFFFFFFFF
                        body = f'goto L_{t:08x};' if t in targets else f'{self.call_to(t)} return;'
                    else:
                        body = self.pre(ins) + f'uint32_t t = {self.rd(ins, 0)}; '
                        if succ[a]:
                            body += 'switch (t) { ' + ' '.join(f'case {t:#x}u: goto L_{t:08x};' for t in succ[a]) + ' default: rt_call(c, t); return; }'
                        else:
                            body += 'rt_call(c, t); return;'
                elif i == X.X86_INS_RET:
                    term = True
                    extra = ins.operands[0].imm & 0xFFFF if ins.operands else 0
                    body = f'c->esp += {4 + extra}; return;'
                elif mn in JCC or mn in ('jecxz', 'jcxz', 'loop', 'loope', 'loopne'):
                    t = ins.operands[0].imm & 0xFFFFFFFF
                    go = f'goto L_{t:08x};' if t in targets else f'{{ {self.call_to(t)} return; }}'
                    if mn in JCC:
                        body = f'if ({CC[JCC[mn]][0]}) {go}'
                    elif mn == 'jecxz':
                        body = f'if (!c->ecx) {go}'
                    elif mn == 'jcxz':
                        raise Unimpl(mn)
                    else:
                        cond = {'loop': '', 'loope': ' && c->zf', 'loopne': ' && !c->zf'}[mn]
                        body = f'if (--c->ecx{cond}) {go}'
                elif i in (X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_RETF, X.X86_INS_IRETD):
                    raise Unimpl(mn)
                else:
                    body = self.gen(m, ins, live[a], entry)
            except Unimpl as e:
                self.unimpl[str(e) if mn != str(e) else mn] += 1
                self.stats['instructions not translated'] += 1
                body = f'rt_trap(c, {a:#x}u, "not translated: {ins.mnemonic} {ins.op_str}");'
                term = True
            if body or lab:
                out.append(f'  {lab}{{ {body} }}' if body else f'  {lab};')
            if not term and (k + 1 == len(addrs) or addrs[k + 1] != nxt):
                if nxt in insns:
                    out.append(f'  goto L_{nxt:08x};')
                    targets.add(nxt)  # label is emitted when that address comes up (it is later in order or handled below)
                else:
                    out.append(f'  rt_trap(c, {nxt:#x}u, "fell off the translated code");')
        out.append('}')
        text = '\n'.join(out)
        # Labels requested after their instruction was already printed (backward fallthrough over an overlap).
        for a in targets:
            if f'L_{a:08x}:' not in text and f'goto L_{a:08x};' in text:
                text = text.replace(f'goto L_{a:08x};', f'{{ rt_trap(c, {a:#x}u, "overlapping code"); }}')
        return text

    def run(self, outdir, chunk):
        os.makedirs(outdir, exist_ok=True)
        self.discover()
        entries = sorted(self.strong | self.weak)
        self.emitted = set(entries)
        self.stats['functions'] = len(entries)
        put(os.path.join(outdir, 'funcs.h'), '#include "rt.h"\n' + ''.join(f'void f_{e:08x}(Cpu *c);\n' for e in entries))
        files = []
        for m in self.mods:
            mine = [e for e in entries if m.base <= e < m.base + m.image_size]
            for k in range(0, len(mine), chunk):
                name = f"m_{m.name.replace('.', '_')}_{k // chunk:03d}.c"
                files.append(name)
                put(os.path.join(outdir, name), '#include "funcs.h"\n' + ''.join(self.emit_func(m, e) + '\n' for e in mine[k:k + chunk]))
        for old in os.listdir(outdir):
            if old.startswith('m_') and old.endswith('.c') and old not in files:
                os.remove(os.path.join(outdir, old))
        hosts = sorted(self.prog.host_imports, key=lambda k: (k[0], str(k[1])))
        with open(os.path.join(outdir, 'tables.c'), 'w') as f:
            f.write('#include "funcs.h"\nconst FnEnt fn_table[] = {\n')
            for e in entries:
                f.write(f'  {{{e:#x}u, f_{e:08x}}},\n')
            f.write(f'}};\nconst unsigned fn_count = {len(entries)};\n')
            f.write('const char *const host_import_names[] = {\n')
            for dll, sym in hosts:
                f.write(f'  "{dll}!{sym if isinstance(sym, str) else "#" + str(sym)}",\n')
            f.write(f'}};\nconst unsigned host_import_count = {len(hosts)};\n')
            f.write('const SymEnt sym_table[] = {\n')
            nsym = 0
            for m in self.mods:
                for n, r in sorted(m.exports.items()):
                    f.write(f'  {{"{m.name}", "{n}", {m.base + r:#x}u}},\n')
                    nsym += 1
            f.write(f'  {{0, 0, 0}}\n}};\nconst unsigned sym_count = {nsym};\n')
            order, done = [], set()

            def visit(mm):
                if mm.name in done:
                    return
                done.add(mm.name)
                for dll in dict.fromkeys(d for d, _, _ in mm.imports):
                    if dll in self.prog.modules:
                        visit(self.prog.modules[dll])
                order.append(mm)
            for mm in sorted(self.prog.modules.values(), key=lambda x: (not x.is_dll, x.name)):
                visit(mm)
            f.write('const ModEnt mod_table[] = {\n')
            for mm in order:
                deps = ','.join(dict.fromkeys(d for d, _, _ in mm.imports if d in self.prog.modules))
                f.write(f'  {{"{mm.name}", {mm.base:#x}u, {mm.image_size:#x}u, {(mm.base + mm.entry_rva) if mm.entry_rva else 0:#x}u, {int(mm.is_dll)}, "{deps}"}},\n')
            f.write(f'}};\nconst unsigned mod_count = {len(order)};\n')
        # Memory image: every module mapped at its final base, host imports pointing at HOST_BASE + 4*id.
        for hid, key in enumerate(hosts):
            for addr in self.prog.host_imports[key]:
                mm = self.prog.module_at(addr)
                struct.pack_into('<I', mm.image, addr - mm.base, 0xF0000000 + 4 * hid)
        with open(os.path.join(outdir, 'image.bin'), 'wb') as f:
            mods = list(self.prog.modules.values())
            f.write(struct.pack('<I', len(mods)))
            for mm in mods:
                f.write(struct.pack('<II', mm.base, len(mm.image)))
                f.write(mm.image)
        with open(os.path.join(outdir, 'files.txt'), 'w') as f:
            f.write('\n'.join(files + ['tables.c']) + '\n')
        return files


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('game')
    ap.add_argument('out')
    ap.add_argument('--modules', default='')
    ap.add_argument('--chunk', type=int, default=300)
    a = ap.parse_args()
    prog = Program(a.game)
    names = [n.strip().lower() for n in a.modules.split(',') if n.strip()] or list(prog.modules)
    L = Lifter(prog, names)
    files = L.run(a.out, a.chunk)
    for k, v in L.stats.items():
        print(f'{k:28} {v}')
    tot = L.stats['instructions emitted']
    bad = L.stats['instructions not translated']
    print(f'translated                   {100.0 * (tot - bad) / max(tot, 1):.2f}%  ({len(files)} C files)')
    print('not translated, by kind:', ', '.join(f'{k}:{v}' for k, v in L.unimpl.most_common(40)))
