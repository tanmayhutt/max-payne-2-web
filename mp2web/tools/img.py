# Look inside the memory image: python tools/img.py find <hex dword> | dump <hex addr> [words] | dis <hex addr> [hex bytes]
import struct, sys
def load(path='out/full/image.bin'):
    d = open(path, 'rb').read(); n = struct.unpack_from('<I', d)[0]; o = 4; segs = []
    for _ in range(n):
        a, l = struct.unpack_from('<II', d, o); segs.append((a, d[o + 8:o + 8 + l])); o += 8 + l
    return segs
def main():
    segs = load(); cmd = sys.argv[1]; v = int(sys.argv[2], 16)
    if cmd == 'find':
        pat = struct.pack('<I', v)
        for a, b in segs:
            i = b.find(pat)
            while i >= 0: print('%08x' % (a + i)); i = b.find(pat, i + 1)
    elif cmd == 'dis':
        import capstone
        n = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x80
        for a, b in segs:
            if a <= v < a + len(b):
                for i in capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32).disasm(b[v - a:v - a + n], v): print('%08x %s %s' % (i.address, i.mnemonic, i.op_str))
    elif cmd == 'dump':
        n = int(sys.argv[3]) if len(sys.argv) > 3 else 16
        for a, b in segs:
            if a <= v < a + len(b):
                for k in range(n):
                    o = v - a + 4 * k
                    print('%08x: %08x' % (v + 4 * k, struct.unpack_from('<I', b, o)[0]))
main()
