"""compose.py [out/dump] [frame.png]: put the textured quads of one dumped frame (MP2_DUMP=<frame>) together as a PNG.
Handles what the intro videos use: screen-space quads (triangle strips) with X8R8G8B8 textures."""
import glob, struct, sys, zlib
d = sys.argv[1] if len(sys.argv) > 1 else 'out/dump'
out = sys.argv[2] if len(sys.argv) > 2 else d + '/frame.png'
W, H = 1024, 768
img = bytearray(W * H * 3)
for txt in sorted(glob.glob(d + '/draw*.txt')):
    lines = open(txt).read().splitlines()
    head = lines[0].split()
    fmt, tw, th, pitch = int(head[11]), int(head[13]), int(head[14]), int(head[16])
    try:
        raw = open(txt[:-4] + '.raw', 'rb').read()
    except FileNotFoundError:
        continue
    if fmt not in (21, 22):
        print(txt, 'format', fmt, 'skipped'); continue
    v = [[float(t.split('/')[0]) for t in l.split()] for l in lines[1:]]
    xs = [p[0] for p in v]; ys = [p[1] for p in v]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    u0 = min(p[-2] for p in v); u1 = max(p[-2] for p in v); v0 = min(p[-1] for p in v); v1 = max(p[-1] for p in v)
    for y in range(max(0, round(y0)), min(H, round(y1))):
        ty = min(th - 1, int((v0 + (v1 - v0) * (y + 0.5 - y0) / (y1 - y0)) * th))
        for x in range(max(0, round(x0)), min(W, round(x1))):
            tx = min(tw - 1, int((u0 + (u1 - u0) * (x + 0.5 - x0) / (x1 - x0)) * tw))
            o = ty * pitch + tx * 4
            img[(y * W + x) * 3:(y * W + x) * 3 + 3] = bytes((raw[o + 2], raw[o + 1], raw[o]))
def chunk(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b))
rows = b''.join(b'\0' + bytes(img[y * W * 3:(y + 1) * W * 3]) for y in range(H))
open(out, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))
print('wrote', out)
