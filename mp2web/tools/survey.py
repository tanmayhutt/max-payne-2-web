"""Census of the game's machine code: what the translator has to handle, and how much of it."""
import collections
import struct
import sys

import capstone
from capstone import x86 as X

from pe import Program

prog = Program(sys.argv[1])
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = True

G = collections.Counter()
mn_all = collections.Counter()
print(f"{'module':30} {'base':>10} {'code KB':>8} {'funcs':>6} {'insns':>8} {'exports':>7} {'relocs':>7}")
for m in prog.modules.values():
    # Seeds: entry point, exports, and every relocated dword that points into code.
    seeds = set()
    if m.entry_rva:
        seeds.add(m.entry_rva)
    seeds.update(m.exports.values())
    seeds.update(m.export_ords.values())
    code_ptr = 0
    for r in m.reloc_rvas:
        t = m.u32(r) - m.base
        if 0 <= t < m.image_size and m.is_code(t) and not m.is_code(r):
            seeds.add(t)
            code_ptr += 1
    if not m.reloc_rvas:  # the .exe: scan data sections for dwords that point into code
        for s in m.sections:
            if s.executable:
                continue
            for o in range(s.va, s.va + min(s.vsize, s.raw_size) - 3, 4):
                t = m.u32(o) - m.base
                if 0 <= t < m.image_size and m.is_code(t):
                    seeds.add(t)
    seen, funcs, work = set(), set(seeds), list(seeds)
    n_ins = 0
    while work:
        a = work.pop()
        while a not in seen and m.is_code(a):
            ins = next(md.disasm(bytes(m.image[a:a + 16]), m.base + a, 1), None)
            if ins is None:
                G['undecodable'] += 1
                break
            seen.add(a)
            n_ins += 1
            mn_all[ins.mnemonic] += 1
            grp = set(ins.groups)
            if X.X86_GRP_FPU in grp or ins.mnemonic.startswith('f') and ins.mnemonic not in ('fs',):
                G['x87'] += 1
            if X.X86_GRP_MMX in grp:
                G['mmx'] += 1
            if X.X86_GRP_SSE1 in grp or X.X86_GRP_SSE2 in grp:
                G['sse'] += 1
            if X.X86_GRP_3DNOW in grp:
                G['3dnow'] += 1
            if ins.prefix[0] in (0xF2, 0xF3) and ins.mnemonic.split()[0].startswith('rep'):
                G['rep string'] += 1
            if any(o.type == X.X86_OP_MEM and o.mem.segment == X.X86_REG_FS for o in ins.operands):
                G['fs: access (SEH/TLS)'] += 1
            nxt = a + ins.size
            if ins.id == X.X86_INS_CALL:
                o = ins.operands[0]
                if o.type == X.X86_OP_IMM:
                    t = o.imm - m.base
                    if m.is_code(t) and t not in funcs:
                        funcs.add(t)
                        work.append(t)
                else:
                    G['indirect call'] += 1
            elif ins.id == X.X86_INS_JMP:
                o = ins.operands[0]
                if o.type == X.X86_OP_IMM:
                    work.append(o.imm - m.base)
                elif o.type == X.X86_OP_MEM and o.mem.index and o.mem.scale == 4:
                    G['jump table'] += 1
                    tb = (o.mem.disp & 0xFFFFFFFF) - m.base
                    while 0 <= tb < m.image_size - 4:
                        t = m.u32(tb) - m.base
                        if not m.is_code(t):
                            break
                        work.append(t)
                        tb += 4
                else:
                    G['indirect jmp'] += 1
                break
            elif X.X86_GRP_JUMP in grp:
                work.append(ins.operands[0].imm - m.base)
            elif ins.id in (X.X86_INS_RET, X.X86_INS_RETF, X.X86_INS_INT3, X.X86_INS_IRETD):
                break
            a = nxt
    code_kb = sum(min(s.vsize, s.raw_size) for s in m.sections if s.executable) // 1024
    G['functions'] += len(funcs)
    G['instructions'] += n_ins
    print(f"{m.name:30} {m.base:#10x} {code_kb:8} {len(funcs):6} {n_ins:8} {len(m.exports):7} {len(m.reloc_rvas):7}")

print()
for k, v in sorted(G.items(), key=lambda kv: -kv[1]):
    print(f"{k:24} {v}")
print(f"\ndistinct mnemonics: {len(mn_all)}")
print('top 60:', ' '.join(f'{k}:{v}' for k, v in mn_all.most_common(60)))
print('rare  :', ' '.join(f'{k}:{v}' for k, v in mn_all.most_common()[60:]))
hi = collections.Counter(d for d, _ in prog.host_imports)
print('\nhost imports:', dict(hi), 'total', len(prog.host_imports))
